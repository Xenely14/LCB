#include <string.h>

#include "riscv64_lower.h"

/* Accept ABI and numbered registers. Print the ABI spelling. */
static const char *const integer_names[32] = {
    "zero", "ra", "sp",  "gp",  "tp",  "t0",  "t1",  "t2", "s0", "s1", "a0",
    "a1",   "a2", "a3",  "a4",  "a5",  "a6",  "a7",  "s2", "s3", "s4", "s5",
    "s6",   "s7", "s8",  "s9",  "s10", "s11", "t3",  "t4", "t5", "t6"};
static const char *const float_names[32] = {
    "ft0", "ft1", "ft2", "ft3", "ft4",  "ft5",  "ft6",  "ft7",  "fs0", "fs1",
    "fa0", "fa1", "fa2", "fa3", "fa4",  "fa5",  "fa6",  "fa7",  "fs2", "fs3",
    "fs4", "fs5", "fs6", "fs7", "fs8",  "fs9",  "fs10", "fs11", "ft8", "ft9",
    "ft10", "ft11"};

int riscv64_asm_register(const char *name) {
    int reg;
    if (!strcmp(name, "fp")) return RVFP;
    if ((name[0] == 'x' || name[0] == 'f') && name[1] >= '0' && name[1] <= '9') {
        int index;
        for (reg = 0, index = 1; name[index] >= '0' && name[index] <= '9'; index++) {
            reg = reg * 10 + name[index] - '0';
            if (reg > 31) return -1;
        }
        return name[index] ? -1 : reg + (name[0] == 'f' ? (int)MIR_FIRST_FLOAT : 0);
    }
    for (reg = 0; reg < 32; reg++)
        if (!strcmp(integer_names[reg], name)) return reg;
    for (reg = 0; reg < 32; reg++)
        if (!strcmp(float_names[reg], name)) return reg + (int)MIR_FIRST_FLOAT;
    return -1;
}

static void register_name(Lowering *lowering, Buffer *buffer, int reg, IrType type) {
    (void)lowering;
    (void)type;
    buffer_string(buffer, reg >= (int)MIR_FIRST_FLOAT ? float_names[reg - (int)MIR_FIRST_FLOAT]
                                                      : integer_names[reg]);
}

static void move(Lowering *lowering, uint32_t destination, uint32_t source, IrType type) {
    bool to_float = mir_class(lowering->machine, destination) == MIR_FLOAT;
    bool from_float = mir_class(lowering->machine, source) == MIR_FLOAT;
    int width = type == IR_F32 ? 4 : 8;

    if (to_float == from_float) {
        riscv64_copy(lowering, destination, source);
    } else if (from_float) {
        lower_emit(lowering, width == 4 ? RISCV_FMV_X_W : RISCV_FMV_X_D, width,
                     mir_reg(destination), mir_reg(source));
    } else {
        lower_emit(lowering, width == 4 ? RISCV_FMV_W_X : RISCV_FMV_D_X, width,
                     mir_reg(destination), mir_reg(source));
    }
}

void riscv64_asm(Lowering *lowering, const IrInstruction *instruction) {
    static const AsmTarget target = {
        &riscv64_target, MIR_CLASS_SIZE, RISCV_TEXT, UINT32_MAX & ~RISCV_ALLOCATABLE_INT,
        riscv64_asm_register, register_name, move, false
    };
    lower_asm(lowering, instruction, &target);
}
