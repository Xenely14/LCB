/* Numeric register names cover all widths. {l} names the first input
 * of a three-register instruction, {i} adds the immediate suffix and
 * {c} names a branch condition. */
#include "riscv64.h"

static const MirOpcodeInfo opcode_table[RISCV_OPCOUNT] = {
    [RISCV_COPY] = {"mv {0}, {1}", "du", true},
    [RISCV_LI] = {"li {0}, {1}", "d-", false}, /* the assembler itself expands any 64-bit value */
    [RISCV_LLA] = {"lla {0}, {1}", "d-", false},
    /* PIC la also works with assemblers that predate the lga mnemonic. */
    [RISCV_LGA] = {".option push\n\t.option pic\n\tla {0}, {1}\n\t.option pop", "d-", false},
    [RISCV_LLA_TLS_IE] = {"la.tls.ie {0}, {1}", "d-", false},
    [RISCV_LLA_TLS_GD] = {"la.tls.gd {0}, {1}", "d-", false},
    [RISCV_LUI_TPREL] = {"lui {0}, %tprel_hi({1})", "d-", false},
    [RISCV_ADD_TPREL] = {"add {0}, {0}, tp, %tprel_add({1})", "m-", false},
    [RISCV_ADDI_TPREL] = {"addi {0}, {0}, %tprel_lo({1})", "m-", false},
    [RISCV_LEA] = {"", "d-", false}, /* printed specially: see print_instruction */
    [RISCV_LBU] = {"lbu {0}, {1}", "d-", false},
    [RISCV_LHU] = {"lhu {0}, {1}", "d-", false},
    [RISCV_LWU] = {"lwu {0}, {1}", "d-", false},
    [RISCV_LD] = {"ld {0}, {1}", "d-", false},
    [RISCV_SB] = {"sb {1}, {0}", "-u", false},
    [RISCV_SH] = {"sh {1}, {0}", "-u", false},
    [RISCV_SW] = {"sw {1}, {0}", "-u", false},
    [RISCV_SD] = {"sd {1}, {0}", "-u", false},
    [RISCV_FENCE] = {"fence rw, rw", "--", false},
    [RISCV_FENCE_ACQUIRE] = {"fence r, rw", "--", false},
    [RISCV_FENCE_RELEASE] = {"fence rw, w", "--", false},
    [RISCV_LR_W] = {"lr.w.aqrl {0}, {1}", "d-", false},
    [RISCV_LR_D] = {"lr.d.aqrl {0}, {1}", "d-", false},
    [RISCV_SC_W] = {"sc.w.aqrl t6, {1}, {0}", "-u", false},
    [RISCV_SC_D] = {"sc.d.aqrl t6, {1}, {0}", "-u", false},
    [RISCV_AMOADD_W] = {"amoadd.w.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOADD_D] = {"amoadd.d.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOAND_W] = {"amoand.w.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOAND_D] = {"amoand.d.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOOR_W] = {"amoor.w.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOOR_D] = {"amoor.d.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOXOR_W] = {"amoxor.w.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOXOR_D] = {"amoxor.d.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOSWAP_W] = {"amoswap.w.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_AMOSWAP_D] = {"amoswap.d.aqrl {0}, {1}, ({l})", "du", false},
    [RISCV_ADD] = {"add{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SUB] = {"sub {0}, {l}, {1}", "mu", false},
    [RISCV_MUL] = {"mul {0}, {l}, {1}", "mu", false},
    [RISCV_MULH] = {"mulh {0}, {l}, {1}", "mu", false},
    [RISCV_MULHU] = {"mulhu {0}, {l}, {1}", "mu", false},
    [RISCV_DIV] = {"div {0}, {l}, {1}", "mu", false},
    [RISCV_DIVU] = {"divu {0}, {l}, {1}", "mu", false},
    [RISCV_REM] = {"rem {0}, {l}, {1}", "mu", false},
    [RISCV_REMU] = {"remu {0}, {l}, {1}", "mu", false},
    [RISCV_ADDW] = {"add{i}w {0}, {l}, {1}", "mu", false},
    [RISCV_SUBW] = {"subw {0}, {l}, {1}", "mu", false},
    [RISCV_MULW] = {"mulw {0}, {l}, {1}", "mu", false},
    [RISCV_DIVW] = {"divw {0}, {l}, {1}", "mu", false},
    [RISCV_DIVUW] = {"divuw {0}, {l}, {1}", "mu", false},
    [RISCV_REMW] = {"remw {0}, {l}, {1}", "mu", false},
    [RISCV_REMUW] = {"remuw {0}, {l}, {1}", "mu", false},
    [RISCV_AND] = {"and{i} {0}, {l}, {1}", "mu", false},
    [RISCV_OR] = {"or{i} {0}, {l}, {1}", "mu", false},
    [RISCV_XOR] = {"xor{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SLL] = {"sll{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SRL] = {"srl{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SRA] = {"sra{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SLLW] = {"sll{i}w {0}, {l}, {1}", "mu", false},
    [RISCV_SRLW] = {"srl{i}w {0}, {l}, {1}", "mu", false},
    [RISCV_SRAW] = {"sra{i}w {0}, {l}, {1}", "mu", false},
    [RISCV_SLT] = {"slt{i} {0}, {l}, {1}", "mu", false},
    [RISCV_SLTU] = {"slt{i}u {0}, {l}, {1}", "mu", false},
    [RISCV_BRANCH] = {"{c} {0}, {1}", "u-", false},
    [RISCV_J] = {"j {0}", "--", false},
    [RISCV_CALL] = {"call {0}", "--", false},
    [RISCV_JALR] = {"jalr ra, {0}, 0", "u-", false},
    [RISCV_RET] = {"ret", "--", false},
    [RISCV_UNIMP] = {"unimp", "--", false},
    [RISCV_TEXT] = {"", "--", false}, /* printed specially: see print_instruction */
    [RISCV_FLD] = {"fld {0}, {1}", "d-", false},
    [RISCV_FSD] = {"fsd {1}, {0}", "-u", false},
    [RISCV_FLW] = {"flw {0}, {1}", "d-", false},
    [RISCV_FSW] = {"fsw {1}, {0}", "-u", false},
    [RISCV_FCOPY] = {"fmv.d {0}, {1}", "du", true}, /* width-independent: see riscv64.h */
    [RISCV_FADD_S] = {"fadd.s {0}, {l}, {1}", "mu", false},
    [RISCV_FADD_D] = {"fadd.d {0}, {l}, {1}", "mu", false},
    [RISCV_FSUB_S] = {"fsub.s {0}, {l}, {1}", "mu", false},
    [RISCV_FSUB_D] = {"fsub.d {0}, {l}, {1}", "mu", false},
    [RISCV_FMUL_S] = {"fmul.s {0}, {l}, {1}", "mu", false},
    [RISCV_FMUL_D] = {"fmul.d {0}, {l}, {1}", "mu", false},
    [RISCV_FDIV_S] = {"fdiv.s {0}, {l}, {1}", "mu", false},
    [RISCV_FDIV_D] = {"fdiv.d {0}, {l}, {1}", "mu", false},
    [RISCV_FNEG_S] = {"fneg.s {0}, {1}", "du", false},
    [RISCV_FNEG_D] = {"fneg.d {0}, {1}", "du", false},
    [RISCV_FEQ_S] = {"feq.s {0}, {l}, {1}", "du", false},
    [RISCV_FEQ_D] = {"feq.d {0}, {l}, {1}", "du", false},
    [RISCV_FLT_S] = {"flt.s {0}, {l}, {1}", "du", false},
    [RISCV_FLT_D] = {"flt.d {0}, {l}, {1}", "du", false},
    [RISCV_FLE_S] = {"fle.s {0}, {l}, {1}", "du", false},
    [RISCV_FLE_D] = {"fle.d {0}, {l}, {1}", "du", false},
    [RISCV_FCVT_D_S] = {"fcvt.d.s {0}, {1}", "du", false},
    [RISCV_FCVT_S_D] = {"fcvt.s.d {0}, {1}", "du", false},
    [RISCV_FCVT_D_W] = {"fcvt.d.w {0}, {1}", "du", false},
    [RISCV_FCVT_D_WU] = {"fcvt.d.wu {0}, {1}", "du", false},
    [RISCV_FCVT_D_L] = {"fcvt.d.l {0}, {1}", "du", false},
    [RISCV_FCVT_D_LU] = {"fcvt.d.lu {0}, {1}", "du", false},
    [RISCV_FCVT_S_W] = {"fcvt.s.w {0}, {1}", "du", false},
    [RISCV_FCVT_S_WU] = {"fcvt.s.wu {0}, {1}", "du", false},
    [RISCV_FCVT_S_L] = {"fcvt.s.l {0}, {1}", "du", false},
    [RISCV_FCVT_S_LU] = {"fcvt.s.lu {0}, {1}", "du", false},
    [RISCV_FCVT_W_D] = {"fcvt.w.d {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_WU_D] = {"fcvt.wu.d {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_L_D] = {"fcvt.l.d {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_LU_D] = {"fcvt.lu.d {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_W_S] = {"fcvt.w.s {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_WU_S] = {"fcvt.wu.s {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_L_S] = {"fcvt.l.s {0}, {1}, rtz", "du", false},
    [RISCV_FCVT_LU_S] = {"fcvt.lu.s {0}, {1}, rtz", "du", false},
    [RISCV_FMV_X_D] = {"fmv.x.d {0}, {1}", "du", false},
    [RISCV_FMV_D_X] = {"fmv.d.x {0}, {1}", "du", false},
    [RISCV_FMV_X_W] = {"fmv.x.w {0}, {1}", "du", false},
    [RISCV_FMV_W_X] = {"fmv.w.x {0}, {1}", "du", false},
};

/* ---------------- target description ---------------- */

/* Registers that need no saving in the prologue come first: the plain
 * temporaries t0..t5, then the argument registers a0..a7, which are already
 * caller-saved so cost nothing extra to use as scratch between calls. s1,
 * s2..s11, the ones find_saved can ask to be saved, come late since using
 * one costs an extra pair of instructions. zero, ra, sp, gp, tp, fp and t6
 * are never handed out (see riscv64.h) and only fill out the table to
 * MIR_CLASS_SIZE entries; select_colors (regalloc.c) walks every one of
 * those entries whenever a register of this class is still wanted, so the
 * array must be exactly that long even though the trailing ones are never
 * matched. */
static const uint8_t integer_order[MIR_CLASS_SIZE] = {
    T0, T1, T2, T3, T4, T5, A0, A1, A2,  A3,  A4,  A5,  A6,  A7,  S1,  S2,
    S3, S4, S5, S6, S7, S8, S9, S10, S11, ZERO, RA, RVSP, GP, TP, RVFP, T6};
/* Relative to MIR_FIRST_FLOAT (select_colors in regalloc.c adds the base
 * itself): the temporaries ft0..ft7 and ft8..ft11 first, since using one
 * costs nothing extra; then fa0..fa7, already caller-saved so just as
 * cheap; fs0, fs1 and fs2..fs11, the ones find_saved can ask to be saved,
 * come last. All 32 float registers are allocatable. */
static const uint8_t float_order[MIR_CLASS_SIZE] = {
    FT0 - FT0, FT1 - FT0, FT2 - FT0,  FT3 - FT0,  FT4 - FT0, FT5 - FT0, FT6 - FT0,  FT7 - FT0,
    FT8 - FT0, FT9 - FT0, FT10 - FT0, FT11 - FT0, FA0 - FT0, FA1 - FT0, FA2 - FT0,  FA3 - FT0,
    FA4 - FT0, FA5 - FT0, FA6 - FT0,  FA7 - FT0,  FS0 - FT0, FS1 - FT0, FS2 - FT0,  FS3 - FT0,
    FS4 - FT0, FS5 - FT0, FS6 - FT0,  FS7 - FT0,  FS8 - FT0, FS9 - FT0, FS10 - FT0, FS11 - FT0};

/* FLD/FSD preserve NaN-boxed f32 values, including the upper bits. */
const MirTarget riscv64_target = {opcode_table,
                                  {RISCV_ALLOCATABLE_INT, 0xffffffffu},
                                  {integer_order, float_order},
                                  {RISCV_LD, RISCV_FLD}, {RISCV_SD, RISCV_FSD}, 8};

/* ---------------- operands ---------------- */

typedef struct {
    Compiler *compiler;
    const MirFunction *machine;
    uint32_t function_index;
    Riscv64Frame frame;
} Emitter;

static void print_register(Emitter *emitter, uint32_t reg) {
    if (reg >= MIR_FIRST_FLOAT)
        buffer_printf(&emitter->compiler->assembly, "f%u", (unsigned)(reg - MIR_FIRST_FLOAT));
    else
        buffer_printf(&emitter->compiler->assembly, "x%u", (unsigned)reg);
}

static void print_line(Emitter *emitter, const char *text) {
    buffer_printf(&emitter->compiler->assembly, "\t%s\n", text);
}

/* "li reg, value" for any 64-bit value: unlike aarch64's "mov", GNU-as's
 * RISC-V "li" pseudo-instruction does expand an arbitrary constant into
 * however many real instructions it needs by itself (confirmed against the
 * assembler, not assumed: see the comment on RISCV_LI above). */
static void print_li(Emitter *emitter, uint32_t reg, uint64_t value) {
    Buffer *assembly = &emitter->compiler->assembly;
    buffer_string(assembly, "\tli ");
    print_register(emitter, reg);
    buffer_printf(assembly, ", %lld\n", (long long)value);
}

static void print_address(Emitter *emitter, uint32_t destination, uint32_t base, int64_t offset) {
    Buffer *assembly = &emitter->compiler->assembly;
    if (riscv64_fits_immediate(offset)) {
        buffer_printf(assembly, "\taddi x%u, x%u, %lld\n", destination, base, (long long)offset);
    } else {
        print_li(emitter, T6, (uint64_t)offset);
        buffer_printf(assembly, "\tadd x%u, x%u, x%u\n", destination, base, T6);
    }
}

/* A callee-saved register's own save or restore in the prologue/epilogue,
 * always 8 bytes, at a fixed offset from x8: "sd"/"ld" for an integer one,
 * "fsd"/"fld" for a float one (see the enum comment on riscv64.h on why one
 * width suffices for every float register regardless of f32 or f64). */
static void print_saved(Emitter *emitter, uint32_t reg, int64_t offset, bool load) {
    Buffer *assembly = &emitter->compiler->assembly;
    bool is_float = reg >= MIR_FIRST_FLOAT;
    buffer_string(assembly, is_float ? (load ? "\tfld " : "\tfsd ") : (load ? "\tld " : "\tsd "));
    print_register(emitter, reg);
    buffer_printf(assembly, ", %lld(x8)\n", (long long)offset);
}

/* Resolves a MIR_FRAME/MIR_ARGUMENTS-relative memory operand against the
 * frame layout, the way x86's and aarch64's own print_memory do; unlike
 * them, a load or store's displacement field is only 12 bits wide here, so
 * when the resolved offset does not fit, the address is first built in the
 * scratch register t6 (never allocated: see riscv64.h) and the operand is
 * rewritten to read through that instead. Called before an instruction's
 * operands are stamped into its template, so the rest of print_instruction
 * never needs to know this happened. */
static void resolve_memory_operand(Emitter *emitter, MirOperand *operand) {
    int64_t displacement = riscv64_memory_offset(&emitter->frame, operand);
    uint32_t base = riscv64_memory_base(operand);
    if (!riscv64_fits_immediate(displacement)) {
        print_address(emitter, T6, base, displacement);
        base = T6;
        displacement = 0;
    }
    operand->reg = base;
    operand->immediate = displacement;
}

static void print_memory(Emitter *emitter, const MirOperand *operand) {
    Buffer *assembly = &emitter->compiler->assembly;
    if (operand->immediate) buffer_printf(assembly, "%lld", (long long)operand->immediate);
    buffer_string(assembly, "(");
    print_register(emitter, operand->reg);
    buffer_string(assembly, ")");
}

static void print_operand(Emitter *emitter, const MirOperand *operand, int width) {
    (void)width; /* a RISC-V register has no width-dependent name (see the file comment) */
    switch (operand->kind) {
    case MIR_REG: print_register(emitter, operand->reg); break;
    case MIR_IMMEDIATE:
        buffer_printf(&emitter->compiler->assembly, "%lld", (long long)operand->immediate);
        break;
    case MIR_MEMORY: print_memory(emitter, operand); break;
    case MIR_BLOCK:
        emit_block_label(emitter->compiler, emitter->function_index, (uint32_t)operand->immediate);
        break;
    case MIR_SYMBOL: append_asm_name(&emitter->compiler->assembly, operand->symbol); break;
    default: break;
    }
}

static void print_instruction(Emitter *emitter, const MirInstruction *instruction_in) {
    static const char *const condition_names[] = {"beqz", "bnez"};
    MirInstruction instruction = *instruction_in; /* a local copy: resolve_memory_operand may adjust it */
    Buffer *assembly = &emitter->compiler->assembly;
    const char *cursor;
    int memory_operand = -1;

    if (instruction.opcode == RISCV_LEA) { /* a MIR_FRAME/MIR_ARGUMENTS address: not a real instruction */
        int64_t offset = riscv64_memory_offset(&emitter->frame, &instruction.operands[1]);
        uint32_t base = riscv64_memory_base(&instruction.operands[1]);
        print_address(emitter, instruction.operands[0].reg, base, offset);
        return;
    }
    if (instruction.opcode == RISCV_TEXT) { /* inline asm: already-expanded text (riscv64_asm.c) */
        buffer_string(assembly, "\t");
        buffer_string(assembly, instruction.text);
        buffer_string(assembly, "\n");
        return;
    }
    switch (instruction.opcode) {
    case RISCV_LBU:
    case RISCV_LHU:
    case RISCV_LWU:
    case RISCV_LD:
    case RISCV_FLD:
    case RISCV_FLW: memory_operand = 1; break;
    case RISCV_SB:
    case RISCV_SH:
    case RISCV_SW:
    case RISCV_SD:
    case RISCV_FSD:
    case RISCV_FSW: memory_operand = 0; break;
    default: break;
    }
    if (memory_operand >= 0) resolve_memory_operand(emitter, &instruction.operands[memory_operand]);

    cursor = opcode_table[instruction.opcode].text;
    buffer_string(assembly, "\t");
    for (; *cursor; cursor++) {
        if (*cursor != '{') {
            buffer_put(assembly, cursor, 1);
            continue;
        }
        cursor++;
        if (*cursor == '0' || *cursor == '1')
            print_operand(emitter, &instruction.operands[*cursor - '0'], instruction.width);
        else if (*cursor == 'l')
            print_register(emitter, mir_left_reg(&instruction));
        else if (*cursor == 'i') {
            if (instruction.operands[1].kind == MIR_IMMEDIATE) buffer_string(assembly, "i");
        } else
            buffer_string(assembly, condition_names[instruction.condition]);
        cursor++; /* '}' */
    }
    buffer_string(assembly, "\n");
}

/* ---------------- stack frame ---------------- */

/* Save only the callee-saved registers written by the function, plus fp and ra. */
bool riscv64_prepare_frame(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine, Riscv64Frame *frame) {
    riscv64_lower(compiler, symbol, machine);
    if (!mir_allocate_registers(compiler, symbol, machine, &riscv64_target)) return false;
    frame->saved_count = mir_saved_registers(frame->saved, machine->written & RISCV_CALLEE_SAVED);
    frame->saved_size = round_up(8 * (uint64_t)frame->saved_count, 16);
    frame->size = round_up(machine->frame_size, 16) + frame->saved_size;
    frame->arguments_offset = 16 + (int64_t)round_up(machine->variadic_save_size, 16);
    return true;
}

/* ra and fp are saved and restored with a small, always-encodable fixed
 * adjustment, 16 bytes ordinarily; the rest of the frame (locals and any
 * s1/s2..s11 saved) is reserved separately through the t6 scratch register,
 * since a frame can be larger than an immediate "addi" can encode directly
 * (see docs/ARCHITECTURE.md's frame size budget). fp then points exactly
 * that fixed adjustment below the incoming stack pointer, whatever the
 * frame's own size, which is what makes arguments_offset a plain constant
 * below -- the same invariant arm64_emit.c keeps for aarch64's x29.
 *
 * A variadic function grows that fixed adjustment by its own
 * variadic_save_size, rounded up to keep sp aligned. riscv64_entry arranges, via
 * MIR_ARGUMENTS operands of their own with a negative displacement, to save
 * its unnamed argument registers into exactly the bytes this opens up right
 * below where MIR_ARGUMENTS now starts. A va_list is nothing but a pointer
 * on this target (riscv64_vastart), so this is what lets it walk from those
 * saved registers straight into the real incoming stack arguments with no
 * seam to branch on, the way riscv64-gcc's own output does (confirmed
 * against its disassembly). An ordinary function leaves variadic_save_size
 * at 0, so neither the adjustment nor arguments_offset changes for it. */
static void prologue(Emitter *emitter, const IrSymbol *symbol) {
    Buffer *assembly = &emitter->compiler->assembly;
    const Riscv64Frame *frame = &emitter->frame;
    int index;

    emit_function_start(emitter->compiler, symbol);
    buffer_printf(assembly, "\taddi sp, sp, -%lld\n", (long long)frame->arguments_offset);
    buffer_printf(assembly, "\tsd x%u, 8(sp)\n", (unsigned)RA);
    buffer_printf(assembly, "\tsd x%u, 0(sp)\n", (unsigned)RVFP);
    print_line(emitter, "mv x8, sp");
    if (frame->size) {
        print_li(emitter, T6, frame->size);
        buffer_printf(assembly, "\tsub sp, sp, x%u\n", (unsigned)T6);
    }
    for (index = 0; index < frame->saved_count; index++)
        print_saved(emitter, frame->saved[index], -8 * (index + 1), false);
}

static void epilogue(Emitter *emitter) {
    Buffer *assembly = &emitter->compiler->assembly;
    const Riscv64Frame *frame = &emitter->frame;
    int index;
    for (index = frame->saved_count; index-- > 0;)
        print_saved(emitter, frame->saved[index], -8 * (index + 1), true);
    /* The frame pointer stays fixed through every dynamic allocation. */
    print_line(emitter, "mv sp, x8");
    buffer_printf(assembly, "\tld x%u, 8(sp)\n", (unsigned)RA);
    buffer_printf(assembly, "\tld x%u, 0(sp)\n", (unsigned)RVFP);
    buffer_printf(assembly, "\taddi sp, sp, %lld\n", (long long)frame->arguments_offset);
    print_line(emitter, "ret");
}

static void print_block(Emitter *emitter, uint32_t index) {
    const MirBlock *block = &emitter->machine->blocks.data[index];
    emit_block_label(emitter->compiler, emitter->function_index, index);
    buffer_string(&emitter->compiler->assembly, ":\n");
    for (uint32_t position = 0; position < block->instructions.length; position++) {
        const MirInstruction *instruction = &block->instructions.data[position];
        if (instruction->opcode == RISCV_RET)
            epilogue(emitter);
        else
            print_instruction(emitter, instruction);
    }
}

void riscv64_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index) {
    Emitter emitter = {.compiler = compiler, .function_index = index};
    MirFunction machine = {0};
    uint32_t block_index;

    if (riscv64_prepare_frame(compiler, symbol, &machine, &emitter.frame)) {
        emitter.machine = &machine;
        prologue(&emitter, symbol);
        for (block_index = 0; block_index < machine.blocks.length; block_index++)
            print_block(&emitter, block_index);
        emit_function_end(compiler, symbol);
    }
    arena_free(&machine.arena);
}
