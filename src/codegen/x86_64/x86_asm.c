#include "x86_lower.h"

static void register_name(Lowering *lowering, Buffer *buffer, int reg, IrType type) {
    uint32_t bits = lower_bits(lowering, type);
    int width = bits <= 8 ? 1 : bits <= 16 ? 2 : bits <= 32 ? 4 : 8;
    buffer_string(buffer, x86_register_name(reg, width));
}

static void move(Lowering *lowering, uint32_t destination, uint32_t source, IrType type) {
    bool to_float = mir_class(lowering->machine, destination) == MIR_FLOAT;
    if (to_float == (mir_class(lowering->machine, source) == MIR_FLOAT))
        lower_copy(lowering, destination, source);
    else
        lower_emit(lowering, X86_MOVD, lower_width(lowering, type), mir_reg(destination),
                 mir_reg(source));
}

void x86_asm(Lowering *lowering, const IrInstruction *instruction) {
    static const AsmTarget target = {
        &x86_target, X86_REGISTER_COUNT, X86_TEXT, MIR_BIT(RSP) | MIR_BIT(RBP),
        x86_register, register_name, move, true
    };
    lower_asm(lowering, instruction, &target);
}
