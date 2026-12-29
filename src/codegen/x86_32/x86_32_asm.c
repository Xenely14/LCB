/* Bind inline asm operands to integer registers and emit the Intel template. */
#include <stdlib.h>
#include <string.h>

#include "x86_32_lower.h"

static int operand_width(Lowering *lowering, IrType type) {
    uint32_t bits;
    if (ir_type_is_float(type) || wide_integer_bits(lowering->compiler, type)) {
        compile_error(lowering->compiler, lowering->line,
                      "x86-32 asm operands require an integer or pointer up to 32 bits");
        return 4;
    }
    bits = x86_32_bits(lowering, type);
    return bits <= 8 ? 1 : bits <= 16 ? 2 : 4;
}

static int fixed_register(Lowering *lowering, const char *name) {
    uint32_t reg;
    if (!strcmp(name, "reg")) return -1;
    for (reg = 0; reg < X86_32_REGISTER_COUNT; reg++) {
        if (strcmp(name, x86_32_register_name(reg, 4))) continue;
        if (reg != ESP && reg != EBP) return (int)reg;
        compile_error(lowering->compiler, lowering->line, "asm cannot use '%s'", name);
        return EAX;
    }
    compile_error(lowering->compiler, lowering->line, "unknown register '%s' in asm", name);
    return EAX;
}

static int free_register(Lowering *lowering, uint32_t taken, int width) {
    uint32_t index;
    for (index = 0; index < X86_32_REGISTER_COUNT; index++) {
        uint32_t reg = x86_32_target.order[MIR_INT][index];
        if (reg != ESP && reg != EBP && !(taken & BIT(reg)) && x86_32_register_name(reg, width))
            return (int)reg;
    }
    compile_error(lowering->compiler, lowering->line, "asm needs more registers than there are");
    return EAX;
}

static const char *expand(Lowering *lowering, const IrAsm *inline_asm, const int *registers,
                          const int *widths, int output, int output_width) {
    Buffer assembly = {0};
    const char *result;
    uint32_t index;
    buffer_string(&assembly, ".intel_syntax noprefix\n\t");
    for (index = 0; index < inline_asm->length; index++) {
        char character = inline_asm->text[index];
        if ((character != '{' && character != '}') ||
            (index + 1 < inline_asm->length && inline_asm->text[index + 1] == character)) {
            buffer_put(&assembly, &character, 1);
            index += character == '{' || character == '}';
        } else if (inline_asm->text[index + 1] == 'o') {
            buffer_string(&assembly, x86_32_register_name((uint32_t)output, output_width));
            index += 4;
        } else {
            uint32_t input = 0;
            for (index++; inline_asm->text[index] != '}'; index++)
                input = input * 10 + (uint32_t)(inline_asm->text[index] - '0');
            buffer_string(&assembly, x86_32_register_name((uint32_t)registers[input], widths[input]));
        }
    }
    buffer_string(&assembly, "\n\t.att_syntax prefix");
    result = arena_strndup(&lowering->machine->arena, assembly.data, assembly.length);
    free(assembly.data);
    return result;
}

void x86_32_asm(Lowering *lowering, const IrInstruction *instruction) {
    const IrAsm *inline_asm = &lowering->function->inline_asms.data[instruction->extra];
    uint32_t count = inline_asm->inputs.length, index, inputs = 0, clobbers = 0, taken;
    int registers[X86_32_REGISTER_COUNT], widths[X86_32_REGISTER_COUNT];
    uint32_t values[X86_32_REGISTER_COUNT];
    int output = -1, output_width = 0, pass;
    MirInstruction *text;

    lowering->compiler->x86_32_inline_asm = true;
    if (count > X86_32_REGISTER_COUNT) {
        compile_error(lowering->compiler, lowering->line, "asm needs more registers than there are");
        return;
    }
    for (index = 0; index < inline_asm->clobbers.length; index++) {
        const char *name = inline_asm->clobbers.data[index];
        if (strcmp(name, "memory") && strcmp(name, "cc")) {
            int reg = fixed_register(lowering, name);
            if (reg < 0) {
                compile_error(lowering->compiler, lowering->line, "asm cannot clobber '%s'", name);
                return;
            }
            clobbers |= BIT(reg);
        }
    }

    for (index = 0; index < count; index++) {
        const IrAsmInput *input = &inline_asm->inputs.data[index];
        int reg = fixed_register(lowering, input->reg);
        widths[index] = operand_width(lowering, input->type);
        registers[index] = reg;
        if (reg < 0) continue;
        if (!x86_32_register_name((uint32_t)reg, widths[index]))
            compile_error(lowering->compiler, lowering->line,
                          "asm register '%s' has no byte operand", input->reg);
        if (inputs & BIT(reg))
            compile_error(lowering->compiler, lowering->line, "asm uses a register for two inputs");
        inputs |= BIT(reg);
    }
    if (inline_asm->output) {
        output_width = operand_width(lowering, instruction->type);
        output = fixed_register(lowering, inline_asm->output);
        if (output >= 0 && !x86_32_register_name((uint32_t)output, output_width))
            compile_error(lowering->compiler, lowering->line,
                          "asm register '%s' has no byte operand", inline_asm->output);
    }
    if (lowering->compiler->failed) return;

    /* Assign byte operands first because esi and edi lack byte names. */
    taken = inputs | clobbers | (output >= 0 ? BIT(output) : 0);
    for (pass = 0; pass < 2; pass++) {
        bool byte_operands = pass == 0;
        for (index = 0; index < count; index++) {
            if (registers[index] >= 0 || (widths[index] == 1) != byte_operands) continue;
            registers[index] = free_register(lowering, taken, widths[index]);
            inputs |= BIT(registers[index]);
            taken |= BIT(registers[index]);
        }
        if (inline_asm->output && output < 0 && (output_width == 1) == byte_operands) {
            output = free_register(lowering, taken, output_width);
            taken |= BIT(output);
        }
    }
    if (lowering->compiler->failed) return;

    for (index = 0; index < count; index++) {
        const IrAsmInput *input = &inline_asm->inputs.data[index];
        values[index] = x86_32_value(lowering, input->value, input->type);
    }
    for (index = 0; index < count; index++)
        x86_32_copy(lowering, (uint32_t)registers[index], values[index]);

    text = x86_32_emit0(lowering, X86_32_TEXT);
    text->text = expand(lowering, inline_asm, registers, widths, output, output_width);
    text->implicit_uses = inputs;
    text->implicit_definitions = clobbers | (output >= 0 ? BIT(output) : 0);
    if (instruction->result)
        x86_32_copy(lowering, lowering->local_registers[instruction->result], (uint32_t)output);
}
