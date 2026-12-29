#include <string.h>

#include "arm64_lower.h"

int arm64_asm_register(const char *name) {
    int number = 0, index;
    if (!strcmp(name, "sp")) return SP;
    if (!strcmp(name, "fp")) return FP;
    if (!strcmp(name, "lr")) return LR;
    if (name[0] != 'w' && name[0] != 'x' && name[0] != 's' && name[0] != 'd') return -1;
    for (index = 1; name[index]; index++) {
        if (name[index] < '0' || name[index] > '9' || number > 31) return -1;
        number = number * 10 + (name[index] - '0');
    }
    if (index == 1) return -1; /* no digits at all */
    if (name[0] == 'w' || name[0] == 'x') return number <= 30 ? number : -1;
    return number <= 31 ? number + (int)MIR_FIRST_FLOAT : -1;
}

static int operand_width(Lowering *lowering, IrType type) {
    if (type == IR_F32) return 4;
    if (type == IR_F64) return 8;
    return arm64_width(lowering, type);
}

static void register_name(Lowering *lowering, Buffer *buffer, int reg, IrType type) {
    int width = operand_width(lowering, type);
    buffer_printf(buffer, "%c%d",
                 reg >= (int)MIR_FIRST_FLOAT ? (width == 4 ? 's' : 'd') : (width == 4 ? 'w' : 'x'),
                 reg >= (int)MIR_FIRST_FLOAT ? reg - (int)MIR_FIRST_FLOAT : reg);
}

static void move(Lowering *lowering, uint32_t destination, uint32_t source, IrType type) {
    bool to_float = mir_class(lowering->machine, destination) == MIR_FLOAT;
    if (to_float == (mir_class(lowering->machine, source) == MIR_FLOAT))
        arm64_copy(lowering, destination, source);
    else
        lower_emit(lowering, ARM64_FMOV, operand_width(lowering, type), mir_reg(destination),
                  mir_reg(source));
}

void arm64_asm(Lowering *lowering, const IrInstruction *instruction) {
    AsmTarget target = {
        &arm64_target, MIR_CLASS_SIZE, ARM64_TEXT, MIR_BIT(SP) | MIR_BIT(FP) | MIR_BIT(LR),
        arm64_asm_register, register_name, move, false
    };
    if (lowering->compiler->macos || lowering->compiler->windows) target.reserved |= MIR_BIT(X18);
    lower_asm(lowering, instruction, &target);
}
