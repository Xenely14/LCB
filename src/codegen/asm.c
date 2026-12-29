/* Inline assembly on targets with 64-bit registers. */
#include <stdlib.h>
#include <string.h>

#include "lower.h"

static int fixed_register(Lowering *lowering, const AsmTarget *target, const char *name) {
    if (!strcmp(name, "reg")) return -1;
    int reg = target->parse(name);
    if (reg >= 0 && !(target->reserved & MIR_BIT(reg))) return reg;
    compile_error(lowering->compiler, lowering->line,
                  reg < 0 ? "unknown register '%s' in asm" : "asm cannot use '%s'", name);
    return -1;
}

static int free_register(Lowering *lowering, const AsmTarget *target, IrType type, uint64_t taken) {
    int reg_class = lower_class(type);
    uint32_t mask = target->machine->allocatable[reg_class];
    for (uint32_t index = 0; index < target->register_count; index++) {
        int reg = target->machine->order[reg_class][index];
        if (!(mask & (1u << reg))) continue;
        if (reg_class == MIR_FLOAT) reg += MIR_FIRST_FLOAT;
        if (!(taken & MIR_BIT(reg))) return reg;
    }
    compile_error(lowering->compiler, lowering->line, "asm needs more registers than there are");
    return 0;
}

/* The verifier has checked placeholders, input numbers and escaped braces. */
static const char *expand(Lowering *lowering, const AsmTarget *target, const IrAsm *code,
                          const int *registers, int output, IrType type) {
    Buffer text = {0};
    if (target->intel_syntax) buffer_string(&text, ".intel_syntax noprefix\n\t");
    for (uint32_t index = 0; index < code->length; index++) {
        char ch = code->text[index];
        if (ch != '{' && ch != '}') {
            buffer_put(&text, &ch, 1);
        } else if (code->text[index + 1] == ch) {
            buffer_put(&text, &ch, 1);
            index++;
        } else if (code->text[index + 1] == 'o') {
            target->print(lowering, &text, output, type);
            index += 4; /* {out} */
        } else {
            uint32_t input = 0;
            while (code->text[++index] != '}') input = input * 10 + (uint32_t)(code->text[index] - '0');
            target->print(lowering, &text, registers[input], code->inputs.data[input].type);
        }
    }
    if (target->intel_syntax) buffer_string(&text, "\n\t.att_syntax prefix");
    const char *result = arena_strndup(&lowering->machine->arena, text.data, text.length);
    free(text.data);
    return result;
}

void lower_asm(Lowering *lowering, const IrInstruction *instruction, const AsmTarget *target) {
    const IrAsm *code = &lowering->function->inline_asms.data[instruction->extra];
    uint32_t count = code->inputs.length;
    int registers[MIR_PHYSICAL_COUNT], output = -1;
    uint32_t values[MIR_PHYSICAL_COUNT];
    uint64_t inputs = 0, clobbers = 0;

    if (count > MIR_PHYSICAL_COUNT) {
        compile_error(lowering->compiler, lowering->line, "asm needs more registers than there are");
        return;
    }
    /* Each constraint names a single physical register, even without a placeholder. */
    for (uint32_t index = 0; index <= count; index++) {
        IrType type = index == count ? instruction->type : code->inputs.data[index].type;
        if (wide_integer_bits(lowering->compiler, type)) {
            compile_error(lowering->compiler, lowering->line, "asm operand exceeds 64 bits");
            return;
        }
    }
    for (uint32_t index = 0; index < code->clobbers.length; index++) {
        const char *name = code->clobbers.data[index];
        if (!strcmp(name, "memory") || !strcmp(name, "cc")) continue;
        int reg = fixed_register(lowering, target, name);
        if (reg < 0) {
            if (!lowering->compiler->failed)
                compile_error(lowering->compiler, lowering->line, "asm cannot clobber '%s'", name);
            return;
        }
        clobbers |= MIR_BIT(reg);
    }
    for (uint32_t index = 0; index < count; index++) {
        int reg = fixed_register(lowering, target, code->inputs.data[index].reg);
        registers[index] = reg;
        if (reg < 0) continue;
        if (inputs & MIR_BIT(reg))
            compile_error(lowering->compiler, lowering->line, "asm uses a register for two inputs");
        inputs |= MIR_BIT(reg);
    }
    if (code->output) output = fixed_register(lowering, target, code->output);
    if (lowering->compiler->failed) return;

    uint64_t taken = inputs | clobbers | (output >= 0 ? MIR_BIT(output) : 0);
    for (uint32_t index = 0; index < count; index++) {
        if (registers[index] >= 0) continue;
        int reg = free_register(lowering, target, code->inputs.data[index].type, taken);
        registers[index] = reg;
        inputs |= MIR_BIT(reg);
        taken |= MIR_BIT(reg);
    }
    if (code->output && output < 0) output = free_register(lowering, target, instruction->type, taken);
    if (lowering->compiler->failed) return;

    /* Materialize every value before writing any fixed input register. */
    for (uint32_t index = 0; index < count; index++) {
        const IrAsmInput *input = &code->inputs.data[index];
        values[index] = lowering->ops->value(lowering, input->value, input->type);
    }
    for (uint32_t index = 0; index < count; index++)
        target->move(lowering, (uint32_t)registers[index], values[index], code->inputs.data[index].type);
    lowering->machine->has_inline_asm = true;
    MirInstruction *text = lower_emit0(lowering, target->text_opcode, 8);
    text->text = expand(lowering, target, code, registers, output, instruction->type);
    text->implicit_uses = inputs;
    text->implicit_definitions = clobbers | (output >= 0 ? MIR_BIT(output) : 0);
    if (instruction->result)
        target->move(lowering, lowering->local_registers[instruction->result], (uint32_t)output, instruction->type);
}
