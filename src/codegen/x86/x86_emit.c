/* AT&T assembly for i386 and x86-64. The instruction tables and stack
 * layouts live with their respective targets. */
#include <string.h>

#include "codegen/x86_32/x86_32.h"
#include "codegen/x86_64/x86.h"

typedef struct {
    Compiler *compiler;
    uint32_t function_index;
    bool mode32;
    union {
        X86Frame frame64;
        X86_32Frame frame32;
    };
} Emitter;

static const char *const names[5][16] = {
    {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil", "r8b", "r9b", "r10b", "r11b", "r12b",
     "r13b", "r14b", "r15b"},
    {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w",
     "r14w", "r15w"},
    {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d", "r10d", "r11d", "r12d",
     "r13d", "r14d", "r15d"},
    {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13",
     "r14", "r15"},
    {"xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
     "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"}};

const char *x86_register_name(int reg, int width) {
    if (reg >= (int)MIR_FIRST_FLOAT) return names[4][reg - (int)MIR_FIRST_FLOAT];
    return names[width == 1 ? 0 : width == 2 ? 1 : width == 4 ? 2 : 3][reg];
}

int x86_register(const char *name) {
    int width_index, reg;
    for (width_index = 0; width_index < 5; width_index++)
        for (reg = 0; reg < 16; reg++)
            if (!strcmp(names[width_index][reg], name))
                return width_index == 4 ? reg + (int)MIR_FIRST_FLOAT : reg;
    return -1;
}

/* Without REX, only the first four registers have low byte names. */
const char *x86_32_register_name(uint32_t reg, int width) {
    if (width == 1 && reg >= ESP) return NULL;
    return names[width == 1 ? 0 : width == 2 ? 1 : 2][reg];
}

static void print_register(Emitter *emitter, uint32_t reg, int width) {
    Buffer *assembly = &emitter->compiler->assembly;
    buffer_string(assembly, "%");
    buffer_string(assembly, emitter->mode32 ? x86_32_register_name(reg, width)
                                            : x86_register_name((int)reg, width));
}

static void print_symbol(Emitter *emitter, const char *name, int relocation) {
    static const char *const suffix[] = {
        [MIR_PLT] = "@PLT", [MIR_GOT] = "@GOTPCREL", [MIR_TPOFF] = "@tpoff",
        [MIR_GOTTPOFF] = "@gottpoff", [MIR_SECREL] = "@SECREL32",
        [MIR_TLSGD] = "@tlsgd", [MIR_TLVP] = "@TLVP",
    };
    static const char *const suffix32[sizeof suffix / sizeof *suffix] = {
        [MIR_GOT] = "@GOT", [MIR_GOTOFF] = "@GOTOFF", [MIR_TLSGD] = "@TLSGD",
        [MIR_SECREL] = "@SECREL32",
    };
    const char *ending = emitter->mode32 ? suffix32[relocation] : suffix[relocation];
    append_asm_name(&emitter->compiler->assembly, name);
    if (ending && !(emitter->compiler->macos && relocation == MIR_PLT))
        buffer_string(&emitter->compiler->assembly, ending);
}

static void print_memory(Emitter *emitter, const MirOperand *operand) {
    Buffer *assembly = &emitter->compiler->assembly;
    uint32_t base = operand->reg;
    int64_t displacement = operand->immediate;
    int width = emitter->mode32 ? 4 : 8;
    if (base == MIR_FRAME || base == MIR_ARGUMENTS) {
        if (emitter->mode32)
            displacement += base == MIR_FRAME ? emitter->frame32.frame_offset : X86_32_ARGUMENTS_OFFSET;
        else
            displacement += base == MIR_FRAME ? emitter->frame64.frame_offset : emitter->frame64.arguments_offset;
        base = emitter->mode32 ? EBP : RBP;
    }
    if (operand->symbol) {
        print_symbol(emitter, operand->symbol, operand->relocation);
        if (displacement) buffer_printf(assembly, "%+lld", (long long)displacement);
    } else if (displacement || (emitter->mode32 && base == MIR_NO_REG)) {
        buffer_printf(assembly, "%lld", (long long)displacement);
    }
    if (base == MIR_NO_REG && (emitter->mode32 || operand->index == MIR_NO_REG)) {
        if (!emitter->mode32) buffer_string(assembly, "(%rip)");
        return;
    }
    buffer_string(assembly, "(");
    if (base != MIR_NO_REG) print_register(emitter, base, width);
    if (!emitter->mode32 && operand->index != MIR_NO_REG) {
        buffer_string(assembly, ",");
        print_register(emitter, operand->index, width);
        buffer_printf(assembly, ",%u", operand->scale ? operand->scale : 1u);
    }
    buffer_string(assembly, ")");
}

static void print_operand(Emitter *emitter, const MirOperand *operand, int width) {
    switch (operand->kind) {
    case MIR_REG: print_register(emitter, operand->reg, width); break;
    case MIR_IMMEDIATE:
        buffer_printf(&emitter->compiler->assembly, "$%lld", (long long)operand->immediate);
        break;
    case MIR_MEMORY: print_memory(emitter, operand); break;
    case MIR_BLOCK: emit_block_label(emitter->compiler, emitter->function_index, (uint32_t)operand->immediate); break;
    case MIR_SYMBOL: print_symbol(emitter, operand->symbol, operand->relocation); break;
    default: break;
    }
}

static void print_line(Emitter *emitter, const char *text) {
    buffer_printf(&emitter->compiler->assembly, "\t%s\n", text);
}

/* {0}, {1} select operands. A trailing b/w/l/q overrides the width.
 * {s} is the size suffix, {f} and {d} select float and movd suffixes,
 * and {c} is the condition. Only expand templates from the opcode tables. */
static void print_instruction(Emitter *emitter, const MirInstruction *instruction) {
    static const char *const condition_names[] = {"o", "no", "b", "ae", "e", "ne", "be", "a",
                                                  "s", "ns", "p", "np", "l", "ge", "le", "g"};
    static const char *const suffix[] = {"", "b", "w", "", "l", "", "", "", "q"};
    Buffer *assembly = &emitter->compiler->assembly;
    bool call = instruction->opcode == (emitter->mode32 ? X86_32_CALL : X86_CALL);
    if (instruction->opcode == (emitter->mode32 ? X86_32_TEXT : X86_TEXT)) {
        print_line(emitter, instruction->text);
        return;
    }
    if (!emitter->mode32 && call && instruction->operands[0].kind == MIR_SYMBOL &&
        instruction->operands[0].relocation == MIR_TLSGD) {
        buffer_string(assembly, "\t.byte 0x66\n\tleaq ");
        print_symbol(emitter, instruction->operands[0].symbol, MIR_TLSGD);
        buffer_string(assembly, "(%rip), %rdi\n\t.byte 0x66, 0x66, 0x48\n\tcall __tls_get_addr@PLT\n");
        return;
    }
    buffer_string(assembly, "\t");
    const MirTarget *target = emitter->mode32 ? &x86_32_target : &x86_target;
    const char *cursor = target->opcode_table[instruction->opcode].text;
    const char *field;
    while ((field = strchr(cursor, '{')) != NULL) {
        if (field != cursor) buffer_put(assembly, cursor, (size_t)(field - cursor));
        cursor = field + 1;
        if (*cursor == '0' || *cursor == '1') {
            const MirOperand *operand = &instruction->operands[*cursor - '0'];
            int width = instruction->width;
            if (cursor[1] != '}') {
                cursor++;
                width = *cursor == 'b' ? 1 : *cursor == 'w' ? 2 : *cursor == 'l' ? 4 : 8;
            }
            if (call && operand->kind != MIR_SYMBOL)
                buffer_string(assembly, "*");
            print_operand(emitter, operand, width);
        } else if (*cursor == 's') {
            buffer_string(assembly, suffix[instruction->width]);
        } else if (*cursor == 'f') {
            buffer_string(assembly, instruction->width == 4 ? "s" : "d");
        } else if (*cursor == 'd') {
            buffer_string(assembly, instruction->width == 4 ? "d" : "q");
        } else {
            buffer_string(assembly, condition_names[instruction->condition]);
        }
        cursor += 2; /* field letter and closing brace */
    }
    if (*cursor) buffer_string(assembly, cursor);
    buffer_string(assembly, "\n");
}

/* ---------------- stack frames ---------------- */

static void prologue32(Emitter *emitter) {
    Buffer *assembly = &emitter->compiler->assembly;
    const X86_32Frame *frame = &emitter->frame32;
    bool windows = emitter->compiler->windows;
    int index;

    print_line(emitter, "pushl %ebp");
    print_line(emitter, "movl %esp, %ebp");
    for (index = 0; index < frame->saved_count; index++)
        buffer_printf(assembly, "\tpushl %%%s\n", names[2][frame->saved[index]]);
    if (windows && frame->reservation >= X86_STACK_PAGE) {
        MirInstruction probe = {0};
        buffer_printf(assembly, "\tmovl $%u, %%esi\n", (unsigned)frame->reservation);
        probe.opcode = X86_32_PROBE_STACK;
        probe.width = 4;
        probe.operands[0] = mir_reg(ESI);
        print_instruction(emitter, &probe);
    } else if (frame->reservation) {
        buffer_printf(assembly, "\tsubl $%u, %%esp\n", (unsigned)frame->reservation);
        if (windows) print_line(emitter, "testl $0, (%esp)");
    }
}

/* Bytes the callee pops after the return address. */
static void epilogue32(Emitter *emitter, int64_t pop_bytes) {
    Buffer *assembly = &emitter->compiler->assembly;
    const X86_32Frame *frame = &emitter->frame32;
    int index;
    if (frame->saved_count)
        buffer_printf(assembly, "\tleal %d(%%ebp), %%esp\n", -4 * frame->saved_count);
    else
        print_line(emitter, "movl %ebp, %esp");
    for (index = frame->saved_count; index-- > 0;)
        buffer_printf(assembly, "\tpopl %%%s\n", names[2][frame->saved[index]]);
    print_line(emitter, "popl %ebp");
    if (pop_bytes)
        buffer_printf(assembly, "\tret $%lld\n", (long long)pop_bytes);
    else
        print_line(emitter, "ret");
}

static void print_push(Emitter *emitter, const char *name) {
    buffer_printf(&emitter->compiler->assembly, "\tpushq %%%s\n", name);
    if (emitter->compiler->windows)
        buffer_printf(&emitter->compiler->assembly, "\t.seh_pushreg %%%s\n", name);
}

static void prologue64(Emitter *emitter) {
    Buffer *assembly = &emitter->compiler->assembly;
    bool windows = emitter->compiler->windows;
    int index;

    print_push(emitter, "rbp");
    if (!windows) print_line(emitter, "movq %rsp, %rbp");
    for (index = 0; index < emitter->frame64.saved_count; index++)
        print_push(emitter, names[3][emitter->frame64.saved[index]]);
    if (emitter->frame64.probe_offset) {
        buffer_printf(assembly, "\tmovl $%u, %%eax\n1:\n\ttestl %%eax, -%lld(%%rsp,%%rax)\n"
                               "\tsubl $%u, %%eax\n\tjae 1b\n",
                      (unsigned)emitter->frame64.probe_offset, (long long)emitter->frame64.stack_size,
                      (unsigned)X86_STACK_PAGE);
    } else if (windows) {
        for (int64_t depth = X86_STACK_PAGE; depth <= emitter->frame64.stack_size; depth += X86_STACK_PAGE)
            buffer_printf(assembly, "\ttestl %%eax, -%lld(%%rsp)\n", (long long)depth);
    }
    if (emitter->frame64.stack_size)
        buffer_printf(assembly, "\tsubq $%lld, %%rsp\n", (long long)emitter->frame64.stack_size);
    if (windows && emitter->frame64.stack_size)
        buffer_printf(assembly, "\t.seh_stackalloc %lld\n", (long long)emitter->frame64.stack_size);
    for (index = 0; index < emitter->frame64.saved_float_count; index++) {
        long long offset = (long long)(emitter->frame64.frame_offset + emitter->frame64.saved_float_slots[index]);
        buffer_printf(assembly, "\tmovaps %%xmm%d, %lld(%%%s)\n",
                      emitter->frame64.saved_floats[index] - MIR_FIRST_FLOAT, offset,
                      windows ? "rsp" : "rbp");
        if (windows)
            buffer_printf(assembly, "\t.seh_savexmm %%xmm%d, %lld\n",
                          emitter->frame64.saved_floats[index] - MIR_FIRST_FLOAT, offset);
    }
    if (windows) {
        print_line(emitter, "movq %rsp, %rbp");
        print_line(emitter, ".seh_setframe %rbp, 0");
        print_line(emitter, ".seh_endprologue");
    }
}

static void epilogue64(Emitter *emitter) {
    Buffer *assembly = &emitter->compiler->assembly;
    int index;
    for (index = 0; index < emitter->frame64.saved_float_count; index++)
        buffer_printf(assembly, "\tmovaps %lld(%%rbp), %%xmm%d\n",
                      (long long)(emitter->frame64.frame_offset + emitter->frame64.saved_float_slots[index]),
                      emitter->frame64.saved_floats[index] - MIR_FIRST_FLOAT);
    if (emitter->compiler->windows)
        buffer_printf(assembly, "\tleaq %lld(%%rbp), %%rsp\n", (long long)emitter->frame64.stack_size);
    else if (emitter->frame64.saved_count)
        buffer_printf(assembly, "\tleaq %d(%%rbp), %%rsp\n", -8 * emitter->frame64.saved_count);
    else
        print_line(emitter, "movq %rbp, %rsp");
    for (index = emitter->frame64.saved_count; index-- > 0;)
        buffer_printf(assembly, "\tpopq %%%s\n", names[3][emitter->frame64.saved[index]]);
    print_line(emitter, "popq %rbp");
    print_line(emitter, "ret");
}

static void print_block(Emitter *emitter, const MirBlock *block, uint32_t index) {
    emit_block_label(emitter->compiler, emitter->function_index, index);
    buffer_string(&emitter->compiler->assembly, ":\n");
    for (uint32_t position = 0; position < block->instructions.length; position++) {
        const MirInstruction *instruction = &block->instructions.data[position];
        if (instruction->opcode != (emitter->mode32 ? X86_32_RET : X86_RET))
            print_instruction(emitter, instruction);
        else if (emitter->mode32)
            epilogue32(emitter, instruction->operands[0].immediate);
        else
            epilogue64(emitter);
    }
}

void x86_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index) {
    Emitter emitter = { .compiler = compiler, .function_index = index,
                        .mode32 = ir_target_pointer_bits(compiler->target) == 32 };
    MirFunction machine = {0};
    bool ready = emitter.mode32 ? x86_32_prepare_frame(compiler, symbol, &machine, &emitter.frame32)
                               : x86_prepare_frame(compiler, symbol, &machine, &emitter.frame64);
    if (ready) {
        emit_function_start(compiler, symbol);
        if (emitter.mode32) prologue32(&emitter);
        else prologue64(&emitter);
        for (uint32_t block = 0; block < machine.blocks.length; block++)
            print_block(&emitter, &machine.blocks.data[block], block);
        emit_function_end(compiler, symbol);
    }
    arena_free(&machine.arena);
}

void x86_32_emit_got_thunk(Compiler *compiler) {
    buffer_printf(&compiler->assembly, "\t.text\n%s:\n\tmovl (%%esp), %%eax\n\tret\n", compiler->x86_32_got_thunk);
}
