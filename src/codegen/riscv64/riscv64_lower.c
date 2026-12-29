/* RV64 instruction selection. Extend narrow integers only where upper bits matter. */
#include "riscv64_lower.h"

/* ---------------- instructions and registers ---------------- */

void riscv64_copy(Lowering *lowering, uint32_t destination, uint32_t source) {
    int reg_class = mir_class(lowering->machine, destination);
    lower_emit(lowering, reg_class == MIR_FLOAT ? RISCV_FCOPY : RISCV_COPY, 8,
                 mir_reg(destination), mir_reg(source));
}

int riscv64_width(Lowering *lowering, IrType type) {
    if (type == IR_F32) return 4; /* lower_bits does not distinguish f32 from f64 (see above) */
    if (type == IR_F64) return 8;
    return lower_bits(lowering, type) <= 32 ? 4 : 8;
}

uint32_t riscv64_number(Lowering *lowering, uint64_t value) {
    if (!value) return ZERO;
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, RISCV_LI, 8, mir_reg(reg), mir_immediate((int64_t)value));
    return reg;
}

/* ---------------- symbol and pool addresses ---------------- */

static uint32_t load_address(Lowering *lowering, const char *label, int opcode) {
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    MirOperand symbol = {0};
    symbol.kind = MIR_SYMBOL;
    symbol.symbol = label;
    symbol.relocation = MIR_DIRECT;
    lower_emit(lowering, opcode, 8, mir_reg(reg), symbol);
    return reg;
}

uint32_t riscv64_symbol_address(Lowering *lowering, const IrSymbol *symbol) {
    bool interposable = lowering->compiler->tls_model == ELF_TLS_GENERAL_DYNAMIC &&
                        ir_symbol_exported(symbol);
    return load_address(lowering, symbol->name, interposable || (symbol->flags & IR_SYMBOL_EXTERN) ?
                        RISCV_LGA : RISCV_LLA);
}

MirOperand riscv64_symbol_target(const IrSymbol *symbol) {
    MirOperand operand = {0};
    operand.kind = MIR_SYMBOL;
    operand.symbol = symbol->name;
    operand.relocation = MIR_DIRECT; /* The linker supplies a PLT entry if needed. */
    return operand;
}

/* ---------------- values ---------------- */

uint32_t riscv64_value(Lowering *lowering, IrOperand operand, IrType type) {
    const IrConstant *constant;
    uint64_t value;
    if (!ir_is_constant(operand)) return lowering->local_registers[operand];
    if (ir_type_is_float(type)) {
        uint32_t size = type == IR_F32 ? 4 : 8;
        double number = ir_constant(lowering->compiler->module, operand)->float_value;
        const char *label = pool_float(lowering->compiler, number, size);
        return riscv64_load(lowering, load_address(lowering, label, RISCV_LLA), size, MIR_FLOAT);
    }
    if (integer_constant(lowering->compiler, operand, &value)) return riscv64_number(lowering, value);
    constant = ir_constant(lowering->compiler->module, operand);
    switch (constant->kind) {
    case IR_CONSTANT_SYMBOL:
        return riscv64_symbol_address(lowering,
                                      ir_symbol_operand(lowering->compiler->module, operand));
    default:
        return load_address(lowering, pool_string(lowering->compiler, constant), RISCV_LLA);
    }
}

/* Use an immediate mask when it fits. The shift pair handles sign extension
 * and larger zero extensions on the base integer ISA. */
uint32_t riscv64_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed) {
    if (bits >= 64) return source;
    if (!is_signed && bits <= 11) return lower_immediate(lowering, RISCV_AND, 8, source, (1u << bits) - 1);
    uint32_t shifted = lower_immediate(lowering, RISCV_SLL, 8, source, 64 - bits);
    return lower_immediate(lowering, is_signed ? RISCV_SRA : RISCV_SRL, 8, shifted, 64 - bits);
}

uint32_t riscv64_invert_bool(Lowering *lowering, uint32_t value) {
    return lower_immediate(lowering, RISCV_XOR, 8, value, 1);
}

/* FEQ, FLT and FLE read floats and produce an integer, even for NaNs. */
static uint32_t float_test(Lowering *lowering, int opcode, int width, uint32_t left, uint32_t right) {
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, opcode, width, mir_reg_pair(result, left), mir_reg(right));
    return result;
}

static uint32_t riscv64_float_compare(Lowering *lowering, int opcode, int width, uint32_t left,
                                      uint32_t right) {
    int equal = width == 4 ? RISCV_FEQ_S : RISCV_FEQ_D;
    int less = width == 4 ? RISCV_FLT_S : RISCV_FLT_D;
    int less_equal = width == 4 ? RISCV_FLE_S : RISCV_FLE_D;
    switch (opcode) {
    case IR_OP_FEQ: return float_test(lowering, equal, width, left, right);
    case IR_OP_FNE: return riscv64_invert_bool(lowering, float_test(lowering, equal, width, left, right));
    case IR_OP_FLT: return float_test(lowering, less, width, left, right);
    case IR_OP_FGT: return float_test(lowering, less, width, right, left);
    case IR_OP_FLE: return float_test(lowering, less_equal, width, left, right);
    case IR_OP_FGE: return float_test(lowering, less_equal, width, right, left);
    }
    /* Only NaNs compare unequal to themselves. */
    uint32_t first = float_test(lowering, equal, width, left, left);
    uint32_t second = float_test(lowering, equal, width, right, right);
    uint32_t ordered = lower_binary_reg(lowering, RISCV_AND, 8, first, second);
    return opcode == IR_OP_FORD ? ordered : riscv64_invert_bool(lowering, ordered);
}

/* ---------------- memory ---------------- */

uint32_t riscv64_address(Lowering *lowering, IrOperand pointer) {
    return riscv64_value(lowering, pointer, IR_PTR);
}

uint32_t riscv64_load(Lowering *lowering, uint32_t address, uint64_t size, int reg_class) {
    uint32_t result = lower_new_reg(lowering, reg_class);
    int opcode = reg_class == MIR_FLOAT ? (size == 4 ? RISCV_FLW : RISCV_FLD)
                 : size == 1            ? RISCV_LBU
                 : size == 2            ? RISCV_LHU
                 : size == 4            ? RISCV_LWU
                                        : RISCV_LD;
    lower_emit(lowering, opcode, size == 8 ? 8 : 4, mir_reg(result), mir_memory(address, 0));
    return result;
}

void riscv64_store(Lowering *lowering, uint32_t address, uint32_t value, uint64_t size) {
    bool is_float = mir_class(lowering->machine, value) == MIR_FLOAT;
    int opcode = is_float    ? (size == 4 ? RISCV_FSW : RISCV_FSD)
                 : size == 1 ? RISCV_SB
                 : size == 2 ? RISCV_SH
                 : size == 4 ? RISCV_SW
                             : RISCV_SD;
    lower_emit(lowering, opcode, size == 8 ? 8 : 4, mir_memory(address, 0), mir_reg(value));
}

static void allocate_dynamic(Lowering *lowering, uint32_t result, uint32_t size, uint64_t align) {
    uint32_t address = lower_binary_reg(lowering, RISCV_SUB, 8, RVSP, size);
    lower_emit(lowering, RISCV_AND, 8, mir_reg(address),
                 mir_reg(riscv64_number(lowering, 0 - align)));
    riscv64_copy(lowering, RVSP, address);
    riscv64_copy(lowering, result, address);
}

static void lower_memory_block(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t arguments[3];
    lower_memory_arguments(lowering, instruction, arguments);
    riscv64_call_runtime(lowering, ir_opcodes[instruction->opcode].name, arguments, 3);
}

static uint32_t field_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t base = riscv64_value(lowering, instruction->first, IR_PTR);
    uint64_t offset = field_offset(lowering->compiler, instruction->type, instruction->extra);
    return offset ? lower_binary_reg(lowering, RISCV_ADD, 8, base, riscv64_number(lowering, offset))
                 : base;
}

static uint32_t element_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t element_size = instruction->opcode == IR_OP_PTRADD
                                ? 1
                                : lowering->compiler->layouts[instruction->type].size;
    uint32_t base = riscv64_value(lowering, instruction->first, IR_PTR), offset_register;
    uint64_t offset_value;

    if (integer_constant(lowering->compiler, instruction->second, &offset_value)) {
        uint64_t bytes = offset_value * element_size;
        return bytes ? lower_binary_reg(lowering, RISCV_ADD, 8, base, riscv64_number(lowering, bytes))
                     : base;
    }
    offset_register = riscv64_value(lowering, instruction->second, IR_ISIZE);
    if (element_size != 1)
        offset_register = lower_binary_reg(lowering, RISCV_MUL, 8, offset_register,
                                         riscv64_number(lowering, element_size));
    return lower_binary_reg(lowering, RISCV_ADD, 8, base, offset_register);
}

/* ---------------- jumps ---------------- */

void riscv64_branch(Lowering *lowering, uint32_t tested, int condition, int64_t if_true,
                    int64_t otherwise) {
    lower_emit(lowering, RISCV_BRANCH, 8, mir_reg(tested), mir_block(if_true))->condition =
        (uint8_t)condition;
    lower_jump(lowering, otherwise);
}

static void branch_out(Lowering *lowering, uint32_t tested, int condition, int64_t if_true) {
    uint32_t next = lower_new_block(lowering);
    riscv64_branch(lowering, tested, condition, if_true, (int64_t)next);
    lowering->block = next;
}

/* ---------------- comparisons and select ---------------- */

/* SLTIU with 1 tests equality to zero. SLTU with x0 on the left tests
 * the opposite condition. Both produce a canonical boolean. */
uint32_t riscv64_test_word(Lowering *lowering, uint32_t value, bool zero) {
    return zero ? lower_immediate(lowering, RISCV_SLTU, 8, value, 1)
                : wide_binary_reg(lowering, RISCV_SLTU, ZERO, value);
}

static MirOperand compare_constant(Lowering *lowering, uint64_t value) {
    if (riscv64_fits_immediate((int64_t)value)) return mir_immediate((int64_t)value);
    return mir_reg(riscv64_number(lowering, value));
}

static uint32_t difference(Lowering *lowering, uint32_t left, MirOperand right) {
    if (right.kind == MIR_IMMEDIATE && !right.immediate) return left;
    if (left == ZERO && right.kind == MIR_REG) return right.reg;
    return lower_binary_operand(lowering, RISCV_XOR, 8, left, right);
}

static void lower_compare(Lowering *lowering, const IrInstruction *instruction) {
    int opcode = instruction->opcode;
    IrType type = instruction->type;
    if (ir_type_is_float(type)) {
        uint32_t left = riscv64_value(lowering, instruction->first, type);
        uint32_t right = riscv64_value(lowering, instruction->second, type);
        set_result(lowering, instruction, riscv64_float_compare(lowering, opcode,
                                                                riscv64_width(lowering, type), left, right));
        return;
    }
    bool equality = opcode == IR_OP_EQ || opcode == IR_OP_NE;
    bool reverse = false, sign = ir_signed_order(opcode);
    if (!equality) opcode = lower_order_opcode(opcode, &reverse);
    uint32_t left = lower_extended(lowering, reverse ? instruction->second : instruction->first, type, sign);
    IrOperand other = reverse ? instruction->first : instruction->second;
    uint64_t value;
    MirOperand right = integer_constant(lowering->compiler, other, &value)
        ? compare_constant(lowering, ir_extend(value, lower_bits(lowering, type), sign))
        : mir_reg(lower_extended(lowering, other, type, sign));
    uint32_t result;
    if (equality) {
        result = riscv64_test_word(lowering, difference(lowering, left, right), opcode == IR_OP_EQ);
    } else {
        result = lower_binary_operand(lowering, sign ? RISCV_SLT : RISCV_SLTU, 8, left, right);
        if (ir_unsigned_order(opcode) == IR_OP_UGE) result = riscv64_invert_bool(lowering, result);
    }
    set_result(lowering, instruction, result);
}

static void lower_select(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t result = lower_new_reg(lowering, lower_class(instruction->type));
    uint32_t condition = lower_extended(lowering, instruction->first, IR_I1, false);
    uint32_t true_block = lower_new_block(lowering);
    uint32_t false_block = lower_new_block(lowering);
    uint32_t end_block = lower_new_block(lowering);

    riscv64_branch(lowering, condition, RISCV_BNEZ, (int64_t)true_block, (int64_t)false_block);

    lowering->block = true_block;
    riscv64_copy(lowering, result, riscv64_value(lowering, instruction->second, instruction->type));
    lower_jump(lowering, (int64_t)end_block);

    lowering->block = false_block;
    riscv64_copy(lowering, result, riscv64_value(lowering, instruction->third, instruction->type));
    lower_jump(lowering, (int64_t)end_block);

    lowering->block = end_block;
    set_result(lowering, instruction, result);
}

/* ---------------- arithmetic ---------------- */

static void lower_binary(Lowering *lowering, const IrInstruction *instruction, int op64, int op32) {
    int width = riscv64_width(lowering, instruction->type);
    int opcode = width == 8 ? op64 : op32;
    uint32_t left = riscv64_value(lowering, instruction->first, instruction->type);
    uint64_t value;
    if (op64 != RISCV_MUL && integer_constant(lowering->compiler, instruction->second, &value)) {
        value = ir_extend(value, lower_bits(lowering, instruction->type), true);
        /* Negate before checking the range. +2048 does not fit in 12 signed bits. */
        if (op64 == RISCV_SUB) value = 0 - value;
        if (riscv64_fits_immediate((int64_t)value)) {
            if (op64 == RISCV_SUB) opcode = width == 8 ? RISCV_ADD : RISCV_ADDW;
            uint32_t result = lower_immediate(lowering, opcode, width, left, (int64_t)value);
            set_result(lowering, instruction, result);
            return;
        }
    }
    uint32_t right = riscv64_value(lowering, instruction->second, instruction->type);
    set_result(lowering, instruction, lower_binary_reg(lowering, opcode, width, left, right));
}

static void lower_addsub_overflow(Lowering *lowering, const IrInstruction *instruction) {
    bool add = instruction->opcode == IR_OP_UADDOF || instruction->opcode == IR_OP_SADDOF;
    bool signed_math = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_SSUBOF;
    uint32_t bits = lower_bits(lowering, instruction->type);
    uint32_t left = lower_extended(lowering, instruction->first, instruction->type, signed_math);
    uint32_t right = lower_extended(lowering, instruction->second, instruction->type, signed_math);
    uint32_t result, sum;
    if (!signed_math && !add) {
        set_result(lowering, instruction, lower_binary_reg(lowering, RISCV_SLTU, 8, left, right));
        return;
    }
    sum = lower_binary_reg(lowering, add ? RISCV_ADD : RISCV_SUB, 8, left, right);
    if (bits < 64) {
        uint32_t narrowed = riscv64_extend_reg(lowering, sum, bits, signed_math);
        result = riscv64_test_word(lowering, difference(lowering, sum, mir_reg(narrowed)), false);
    } else if (!signed_math) {
        result = lower_binary_reg(lowering, RISCV_SLTU, 8, sum, left);
    } else {
        uint32_t left_change = lower_binary_reg(lowering, RISCV_XOR, 8, sum, left);
        uint32_t right_change = lower_binary_reg(lowering, RISCV_XOR, 8, add ? sum : left, right);
        uint32_t signs = lower_binary_reg(lowering, RISCV_AND, 8, left_change, right_change);
        result = lower_binary_reg(lowering, RISCV_SLT, 8, signs, ZERO);
    }
    set_result(lowering, instruction, result);
}

static void lower_shift(Lowering *lowering, const IrInstruction *instruction, int op64, int op32,
                        bool is_signed) {
    int width = riscv64_width(lowering, instruction->type);
    uint32_t shifted = lower_extended(lowering, instruction->first, instruction->type, is_signed);
    uint32_t bits = lower_bits(lowering, instruction->type);
    uint64_t amount;
    MirOperand count;
    if (integer_constant(lowering->compiler, instruction->second, &amount)) {
        count = mir_immediate((int64_t)(amount & (uint64_t)(width * 8 - 1)));
    } else {
        /* Keep unused bits of a narrow count out of the hardware shift mask. */
        uint32_t raw = riscv64_value(lowering, instruction->second, instruction->type);
        count = mir_reg(bits < 8 ? riscv64_extend_reg(lowering, raw, bits, false) : raw);
    }
    int opcode = width == 8 ? op64 : op32;
    set_result(lowering, instruction, lower_binary_operand(lowering, opcode, width, shifted, count));
}

/* ---------------- bit counting and byte swapping ---------------- */

/* The base ISA has no Zbb bit counting instructions. Inputs have been
 * zero-extended to 64 bits, including the values used for clz and ctz. */
/* smear the highest set bit down through every bit below it, so popcount of the
 * result is (position of the highest set bit) + 1; clz is what is left of the type's
 * width once that is subtracted off, which also covers a zero input (nothing to
 * smear, popcount 0, clz is the full width). */
static uint32_t count_leading_zeros(Lowering *lowering, uint32_t value, uint32_t bits) {
    uint32_t smeared = value, width;
    int shift;
    for (shift = 1; shift <= 32; shift *= 2)
        smeared = lower_binary_reg(lowering, RISCV_OR, 8, smeared,
                                 lower_immediate(lowering, RISCV_SRL, 8, smeared, shift));
    width = riscv64_number(lowering, bits);
    return lower_binary_reg(lowering, RISCV_SUB, 8, width, lower_popcount(lowering, smeared, 8));
}

/* isolate the lowest set bit (x & -x), then popcount(isolated - 1) is its index, i.e.
 * ctz. A sentinel bit placed just above the real value stands in for a zero input:
 * it is always the one isolated when the real value is all zero bits, and is never
 * the lowest set bit otherwise, so ctz(0) comes out as the type's width with no
 * separate zero case to handle (bits == 64 has no room left for a sentinel, but also
 * no padding to worry about: the architecture-level zero case already gives 64). */
static uint32_t count_trailing_zeros(Lowering *lowering, uint32_t value, uint32_t bits) {
    uint32_t guarded = value, negated, isolated;
    if (bits < 64)
        guarded = lower_binary_reg(lowering, RISCV_OR, 8, value,
                                 riscv64_number(lowering, (uint64_t)1 << bits));
    negated = lower_binary_reg(lowering, RISCV_SUB, 8, ZERO, guarded);
    isolated = lower_binary_reg(lowering, RISCV_AND, 8, guarded, negated);
    return lower_popcount(lowering, lower_immediate(lowering, RISCV_ADD, 8, isolated, -1), 8);
}

/* the classic mask-and-shift byte reversal, doubling the group size each round: swap
 * 32-bit halves, then 16-bit halves within those, then bytes within those. */
static uint32_t swap_bytes(Lowering *lowering, uint32_t value, uint32_t bits) {
    uint32_t left, right;
    static const uint64_t masks[] = {0x0000ffff0000ffffull, 0x00ff00ff00ff00ffull};
    int shift;

    left = lower_immediate(lowering, RISCV_SLL, 8, value, 32);
    right = lower_immediate(lowering, RISCV_SRL, 8, value, 32);
    value = lower_binary_reg(lowering, RISCV_OR, 8, left, right);

    for (shift = 16; shift >= 8; shift /= 2) {
        uint64_t mask = masks[shift == 16 ? 0 : 1];
        left = lower_binary_reg(lowering, RISCV_AND, 8, value, riscv64_number(lowering, mask));
        left = lower_immediate(lowering, RISCV_SLL, 8, left, shift);
        right = lower_binary_reg(lowering, RISCV_AND, 8, value, riscv64_number(lowering, ~mask));
        right = lower_immediate(lowering, RISCV_SRL, 8, right, shift);
        value = lower_binary_reg(lowering, RISCV_OR, 8, left, right);
    }
    if (bits != 64) /* the reversal above flipped all 8 bytes: bring the real ones down to the bottom */
        value = lower_immediate(lowering, RISCV_SRL, 8, value, 64 - bits);
    return value;
}

uint32_t riscv64_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits) {
    switch (opcode) {
    case IR_OP_CLZ: return count_leading_zeros(lowering, value, bits);
    case IR_OP_CTZ: return count_trailing_zeros(lowering, value, bits);
    case IR_OP_POPCOUNT: return lower_popcount(lowering, value, 8);
    default: return swap_bytes(lowering, value, bits);
    }
}

static void lower_bit_operation(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = lower_bits(lowering, instruction->type);
    uint32_t value = lower_extended(lowering, instruction->first, instruction->type, false);
    set_result(lowering, instruction, riscv64_bit_operation_value(lowering, instruction->opcode, value, bits));
}

/* ---------------- conversions ---------------- */

static void lower_convert(Lowering *lowering, const IrInstruction *instruction) {
    IrType from = instruction->type, to = instruction->extra;
    uint32_t result, operand;
    switch (instruction->opcode) {
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
        result = lower_extended(lowering, instruction->first, from, instruction->opcode == IR_OP_SEXT);
        break;
    case IR_OP_INTTOPTR: result = lower_extended(lowering, instruction->first, from, false); break;
    case IR_OP_TRUNC:
    case IR_OP_PTRTOINT: result = riscv64_value(lowering, instruction->first, from); break;
    case IR_OP_BITCAST:
        operand = riscv64_value(lowering, instruction->first, from);
        if (lower_class(from) == lower_class(to)) { /* same register file: nothing to do */
            result = operand;
            break;
        }
        result = lower_new_reg(lowering, lower_class(to));
        if (ir_type_is_float(from)) { /* fp -> gp: a real bit-reinterpreting move either way,
                                       * never a riscv64_copy ("fmv.d"/"mv" only move within one
                                       * register file: see riscv64.h and riscv64_copy). */
            lower_emit(lowering, from == IR_F32 ? RISCV_FMV_X_W : RISCV_FMV_X_D,
                         from == IR_F32 ? 4 : 8, mir_reg(result), mir_reg(operand));
        } else {
            lower_emit(lowering, to == IR_F32 ? RISCV_FMV_W_X : RISCV_FMV_D_X,
                         to == IR_F32 ? 4 : 8, mir_reg(result), mir_reg(operand));
        }
        break;
    case IR_OP_FPEXT:
        operand = riscv64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, MIR_FLOAT);
        lower_emit(lowering, RISCV_FCVT_D_S, 8, mir_reg(result), mir_reg(operand));
        break;
    case IR_OP_FPTRUNC:
        operand = riscv64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, MIR_FLOAT);
        lower_emit(lowering, RISCV_FCVT_S_D, 4, mir_reg(result), mir_reg(operand));
        break;
    case IR_OP_SITOFP:
    case IR_OP_UITOFP: {
        bool is_signed = instruction->opcode == IR_OP_SITOFP;
        bool source_wide = lower_bits(lowering, from) > 32;
        int opcode;
        operand = lower_extended(lowering, instruction->first, from, is_signed);
        result = lower_new_reg(lowering, MIR_FLOAT);
        if (to == IR_F32)
            opcode = source_wide ? (is_signed ? RISCV_FCVT_S_L : RISCV_FCVT_S_LU)
                                 : (is_signed ? RISCV_FCVT_S_W : RISCV_FCVT_S_WU);
        else
            opcode = source_wide ? (is_signed ? RISCV_FCVT_D_L : RISCV_FCVT_D_LU)
                                 : (is_signed ? RISCV_FCVT_D_W : RISCV_FCVT_D_WU);
        lower_emit(lowering, opcode, to == IR_F32 ? 4 : 8, mir_reg(result), mir_reg(operand));
        break;
    }
    default: { /* fptosi, fptoui: rtz (round toward zero), matching the IR's own semantics;
                * the 32-bit result is sign-extended to the full register by the hardware
                * itself regardless of signedness, like every other 32-bit riscv64 result
                * (confirmed under qemu-riscv64; see riscv64.h). */
        bool is_signed = instruction->opcode == IR_OP_FPTOSI;
        bool dest_wide = lower_bits(lowering, to) > 32;
        int opcode;
        operand = riscv64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, MIR_INT);
        if (from == IR_F32)
            opcode = dest_wide ? (is_signed ? RISCV_FCVT_L_S : RISCV_FCVT_LU_S)
                               : (is_signed ? RISCV_FCVT_W_S : RISCV_FCVT_WU_S);
        else
            opcode = dest_wide ? (is_signed ? RISCV_FCVT_L_D : RISCV_FCVT_LU_D)
                               : (is_signed ? RISCV_FCVT_W_D : RISCV_FCVT_WU_D);
        lower_emit(lowering, opcode, dest_wide ? 8 : 4, mir_reg(result), mir_reg(operand));
        break;
    }
    }
    set_result(lowering, instruction, result);
}

/* ---------------- memory access and addresses ---------------- */

static void lower_load(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = riscv64_address(lowering, instruction->first);
    uint64_t size = lowering->compiler->layouts[instruction->type].size;
    set_result(lowering, instruction,
               riscv64_load(lowering, address, size, lower_class(instruction->type)));
}

static void lower_store(Lowering *lowering, const IrInstruction *instruction) {
    Compiler *compiler = lowering->compiler;
    IrType type = instruction->type;
    const IrTypeInfo *info = &compiler->module->types.data[type];
    uint32_t address = riscv64_address(lowering, instruction->second);
    uint64_t size = compiler->layouts[type].size;
    uint32_t value = riscv64_value(lowering, instruction->first, type);
    if (info->kind == IR_KIND_INT && info->bits < size * 8)
        value = riscv64_extend_reg(lowering, value, info->bits, false);
    riscv64_store(lowering, address, value, size);
}

/* ---------------- atomics ---------------- */

/* (address & 3) * 8: the bit position, within its containing aligned word, of the
 * byte/halfword a subword atomic access targets. */
static uint32_t subword_shift(Lowering *lowering, uint32_t address) {
    uint32_t low_bits = lower_immediate(lowering, RISCV_AND, 8, address, 3);
    return lower_immediate(lowering, RISCV_SLL, 8, low_bits, 3);
}

static uint32_t subword_align(Lowering *lowering, uint32_t address) {
    return lower_binary_reg(lowering, RISCV_AND, 8, address, riscv64_number(lowering, ~(uint64_t)3));
}

static void lower_atomic_load(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = riscv64_address(lowering, instruction->first);
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t result;
    /* A sequentially consistent load must also order preceding stores from
     * objects compiled using the original RVWMO mapping. */
    if (instruction->mode == IR_ORDER_SEQCST) lower_emit0(lowering, RISCV_FENCE, 0);
    result = riscv64_load(lowering, address, size, lower_class(instruction->type));
    if (instruction->mode != IR_ORDER_RELAXED) lower_emit0(lowering, RISCV_FENCE_ACQUIRE, 0);
    set_result(lowering, instruction, result);
}

static void lower_atomic_store(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = riscv64_address(lowering, instruction->second);
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t value = riscv64_value(lowering, instruction->first, instruction->type);
    if (instruction->mode != IR_ORDER_RELAXED) lower_emit0(lowering, RISCV_FENCE_RELEASE, 0);
    riscv64_store(lowering, address, value, size);
    /* Keep this compatible with RCsc loads using the newer ABI mapping. */
    if (instruction->mode == IR_ORDER_SEQCST) lower_emit0(lowering, RISCV_FENCE, 0);
}

static void lower_fence(Lowering *lowering, const IrInstruction *instruction) {
    int opcode = instruction->mode == IR_ORDER_ACQUIRE ? RISCV_FENCE_ACQUIRE :
                 instruction->mode == IR_ORDER_RELEASE ? RISCV_FENCE_RELEASE : RISCV_FENCE;
    lower_emit0(lowering, opcode, 0);
}

static int subword_alu_opcode(int ir_opcode) {
    switch (ir_opcode) {
    case IR_OP_ATOMIC_ADD: return RISCV_ADD;
    case IR_OP_ATOMIC_SUB: return RISCV_SUB;
    case IR_OP_ATOMIC_AND: return RISCV_AND;
    case IR_OP_ATOMIC_OR: return RISCV_OR;
    case IR_OP_ATOMIC_XOR: return RISCV_XOR;
    default: return -1; /* xchg: no computation, just install the new value */
    }
}

/* Keep the LR/SC window in physical registers. Each path is short and
 * register allocation can only insert spills outside it. */
static void lower_subword_atomic(Lowering *lowering, const IrInstruction *instruction,
                                 uint32_t address, uint64_t size) {
    bool compare = instruction->opcode == IR_OP_CMPXCHG;
    int alu_opcode = subword_alu_opcode(instruction->opcode);
    uint32_t operand = riscv64_value(lowering, compare ? instruction->third : instruction->second,
                                     instruction->type);
    uint32_t aligned = subword_align(lowering, address);
    uint32_t shift = subword_shift(lowering, address);
    uint32_t low_mask = riscv64_number(lowering, (1ull << (size * 8)) - 1);
    uint32_t retry_block = lower_new_block(lowering);
    uint32_t store_block = compare ? lower_new_block(lowering) : retry_block;
    uint32_t done_block = lower_new_block(lowering);
    MirOperand location = mir_memory(A0, 0);

    if (compare) {
        uint32_t expected = lower_extended(lowering, instruction->second, instruction->type, false);
        /* Precompute the bit changes. On success, the old field equals expected. */
        operand = lower_binary_reg(lowering, RISCV_XOR, 8, operand, expected);
        operand = lower_binary_reg(lowering, RISCV_AND, 8, operand, low_mask);
        operand = lower_binary_reg(lowering, RISCV_SLL, 8, operand, shift);
        riscv64_copy(lowering, A4, expected);
    }
    riscv64_copy(lowering, A0, aligned);
    riscv64_copy(lowering, A1, shift);
    riscv64_copy(lowering, A2, low_mask);
    riscv64_copy(lowering, A3, operand);
    lower_jump(lowering, (int64_t)retry_block);
    lowering->block = retry_block;

    /* T0 holds the whole word, T1 the old field and T3 the modified bits. */
    lower_emit(lowering, RISCV_LR_W, 4, mir_reg(T0), location);
    riscv64_copy(lowering, T1, T0);
    lower_emit(lowering, RISCV_SRL, 8, mir_reg(T1), mir_reg(A1));
    lower_emit(lowering, RISCV_AND, 8, mir_reg(T1), mir_reg(A2));
    if (compare) {
        riscv64_copy(lowering, T3, T1);
        lower_emit(lowering, RISCV_XOR, 8, mir_reg(T3), mir_reg(A4));
        riscv64_branch(lowering, T3, RISCV_BNEZ, (int64_t)done_block, (int64_t)store_block);
        lowering->block = store_block;
        lower_emit(lowering, RISCV_XOR, 8, mir_reg(T0), mir_reg(A3));
    } else {
        riscv64_copy(lowering, T3, alu_opcode < 0 ? A3 : T1);
        if (alu_opcode >= 0) lower_emit(lowering, alu_opcode, 8, mir_reg(T3), mir_reg(A3));
        lower_emit(lowering, RISCV_XOR, 8, mir_reg(T3), mir_reg(T1));
        lower_emit(lowering, RISCV_AND, 8, mir_reg(T3), mir_reg(A2));
        lower_emit(lowering, RISCV_SLL, 8, mir_reg(T3), mir_reg(A1));
        lower_emit(lowering, RISCV_XOR, 8, mir_reg(T0), mir_reg(T3));
    }
    lower_emit(lowering, RISCV_SC_W, 4, location, mir_reg(T0));
    riscv64_branch(lowering, T6, RISCV_BNEZ, (int64_t)retry_block, (int64_t)done_block);
    lowering->block = done_block;
    set_result(lowering, instruction, T1);
}

static int amo_opcode(int ir_opcode, bool is_doubleword) {
    switch (ir_opcode) {
    case IR_OP_ATOMIC_ADD:
    case IR_OP_ATOMIC_SUB: return is_doubleword ? RISCV_AMOADD_D : RISCV_AMOADD_W;
    case IR_OP_ATOMIC_AND: return is_doubleword ? RISCV_AMOAND_D : RISCV_AMOAND_W;
    case IR_OP_ATOMIC_OR: return is_doubleword ? RISCV_AMOOR_D : RISCV_AMOOR_W;
    case IR_OP_ATOMIC_XOR: return is_doubleword ? RISCV_AMOXOR_D : RISCV_AMOXOR_W;
    default: return is_doubleword ? RISCV_AMOSWAP_D : RISCV_AMOSWAP_W; /* xchg */
    }
}

/* every rmw op maps directly onto a native amo instruction at word or doubleword
 * size (sub by negating the operand first and reusing amoadd: there is no native
 * amosub, the same trick x86_lower.c's xadd path uses); a narrower one goes
 * through the word-aligned retry loop above instead, since amo*.w/d are all this
 * extension offers. every use always carries the strongest ".aqrl" ordering
 * suffix, deliberately over-synchronizing relaxed/acquire/release down to the
 * same code acq_rel/seq_cst already need (see the comment on RISCV_FENCE). */
static void lower_atomic_rmw(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t address = riscv64_address(lowering, instruction->first);
    if (size < 4) {
        lower_subword_atomic(lowering, instruction, address, size);
        return;
    }
    uint32_t value = riscv64_value(lowering, instruction->second, instruction->type);
    if (instruction->opcode == IR_OP_ATOMIC_SUB)
        value = lower_binary_reg(lowering, RISCV_SUB, 8, ZERO, value);
    int opcode = amo_opcode(instruction->opcode, size == 8);
    uint32_t old = lower_binary_reg(lowering, opcode, (int)size, address, value);
    set_result(lowering, instruction, old);
}

static void lower_cmpxchg(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t address = riscv64_address(lowering, instruction->first);
    if (size < 4) {
        lower_subword_atomic(lowering, instruction, address, size);
        return;
    }
    uint32_t retry_block = lower_new_block(lowering), store_block = lower_new_block(lowering),
             done_block = lower_new_block(lowering);
    /* LR.W sign-extends. Prepare both operands before the reservation. */
    uint32_t expected = lower_extended(lowering, instruction->second, instruction->type, true);
    uint32_t desired = riscv64_value(lowering, instruction->third, instruction->type);
    MirOperand location = mir_memory(A0, 0);
    riscv64_copy(lowering, A0, address);
    riscv64_copy(lowering, A1, expected);
    riscv64_copy(lowering, A2, desired);
    lower_jump(lowering, (int64_t)retry_block);
    lowering->block = retry_block;
    lower_emit(lowering, size == 8 ? RISCV_LR_D : RISCV_LR_W, (int)size, mir_reg(T0), location);
    riscv64_copy(lowering, T1, T0);
    lower_emit(lowering, RISCV_XOR, 8, mir_reg(T1), mir_reg(A1));
    riscv64_branch(lowering, T1, RISCV_BNEZ, (int64_t)done_block, (int64_t)store_block);
    lowering->block = store_block;
    lower_emit(lowering, size == 8 ? RISCV_SC_D : RISCV_SC_W, (int)size, location, mir_reg(A2));
    riscv64_branch(lowering, T6, RISCV_BNEZ, (int64_t)retry_block, (int64_t)done_block);
    lowering->block = done_block;
    set_result(lowering, instruction, T0);
}

/* General Dynamic resolves an index pair at runtime. Executables can form
 * the address from tp and a Local Exec or Initial Exec offset. */
static void lower_tls_address(Lowering *lowering, const IrInstruction *instruction) {
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    uint32_t result;
    MirOperand label = {0};
    label.kind = MIR_SYMBOL;
    label.symbol = symbol->name;
    label.relocation = MIR_DIRECT;

    if (lowering->compiler->tls_model == ELF_TLS_GENERAL_DYNAMIC) {
        uint32_t index = load_address(lowering, symbol->name, RISCV_LLA_TLS_GD);
        riscv64_call_runtime(lowering, "__tls_get_addr", &index, 1);
        result = A0;
    } else if (symbol->flags & IR_SYMBOL_EXTERN) {
        result = load_address(lowering, symbol->name, RISCV_LLA_TLS_IE);
        result = lower_binary_reg(lowering, RISCV_ADD, 8, result, TP);
    } else {
        result = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, RISCV_LUI_TPREL, 8, mir_reg(result), label);
        lower_emit(lowering, RISCV_ADD_TPREL, 8, mir_reg(result), label);
        lower_emit(lowering, RISCV_ADDI_TPREL, 8, mir_reg(result), label);
    }
    set_result(lowering, instruction, result);
}

/* ---------------- branches ---------------- */

static void branch_case(Lowering *lowering, uint32_t value, uint32_t bits,
                        uint64_t low, uint64_t span, int64_t target) {
    if (!span) {
        if (bits == 1 && low) branch_out(lowering, value, RISCV_BNEZ, target);
        else branch_out(lowering, difference(lowering, value, compare_constant(lowering, low)), RISCV_BEQZ, target);
        return;
    }
    if (low) {
        uint64_t delta = 0 - ir_extend(low, bits, true);
        value = lower_binary_operand(lowering, RISCV_ADD, 8, value, compare_constant(lowering, delta));
        value = riscv64_extend_reg(lowering, value, bits, false);
    }
    if (span != UINT64_MAX && riscv64_fits_immediate((int64_t)(span + 1))) {
        uint32_t inside = lower_immediate(lowering, RISCV_SLTU, 8, value, (int64_t)(span + 1));
        branch_out(lowering, inside, RISCV_BNEZ, target);
    } else {
        uint32_t beyond = wide_binary_reg(lowering, RISCV_SLTU, riscv64_number(lowering, span), value);
        branch_out(lowering, beyond, RISCV_BEQZ, target);
    }
}

static void lower_branch(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t value;
    if (integer_constant(lowering->compiler, instruction->first, &value)) {
        lower_jump(lowering, mir_pending_block((value & 1) ? instruction->second : instruction->third));
        return;
    }
    riscv64_branch(lowering, lower_extended(lowering, instruction->first, IR_I1, false), RISCV_BNEZ,
                  mir_pending_block(instruction->second), mir_pending_block(instruction->third));
}

/* ---------------- instruction dispatch ---------------- */

static void lower_instruction(Lowering *lowering, const IrInstruction *instruction, bool in_entry) {
    if (lowering->compiler->wide_integer && lower_wide(lowering, instruction)) return;
    if (ir_is_comparison(instruction->opcode)) {
        lower_compare(lowering, instruction);
        return;
    }
    if (ir_is_cast(instruction->opcode)) {
        lower_convert(lowering, instruction);
        return;
    }
    bool single = instruction->type == IR_F32;
    switch (instruction->opcode) {
    case IR_OP_ADD: lower_binary(lowering, instruction, RISCV_ADD, RISCV_ADDW); break;
    case IR_OP_SUB: lower_binary(lowering, instruction, RISCV_SUB, RISCV_SUBW); break;
    case IR_OP_MUL: lower_binary(lowering, instruction, RISCV_MUL, RISCV_MULW); break;
    case IR_OP_UADDOF: case IR_OP_SADDOF:
    case IR_OP_USUBOF: case IR_OP_SSUBOF: lower_addsub_overflow(lowering, instruction); break;
    case IR_OP_UMULH: case IR_OP_SMULH:
    case IR_OP_UMULOF: case IR_OP_SMULOF: lower_word_product(lowering, instruction); break;
    case IR_OP_AND: lower_binary(lowering, instruction, RISCV_AND, RISCV_AND); break;
    case IR_OP_OR: lower_binary(lowering, instruction, RISCV_OR, RISCV_OR); break;
    case IR_OP_XOR: lower_binary(lowering, instruction, RISCV_XOR, RISCV_XOR); break;
    case IR_OP_SHL: lower_shift(lowering, instruction, RISCV_SLL, RISCV_SLLW, false); break;
    case IR_OP_LSHR: lower_shift(lowering, instruction, RISCV_SRL, RISCV_SRLW, false); break;
    case IR_OP_ASHR: lower_shift(lowering, instruction, RISCV_SRA, RISCV_SRAW, true); break;
    case IR_OP_FADD: lower_reg_float(lowering, instruction, single ? RISCV_FADD_S : RISCV_FADD_D); break;
    case IR_OP_FSUB: lower_reg_float(lowering, instruction, single ? RISCV_FSUB_S : RISCV_FSUB_D); break;
    case IR_OP_FMUL: lower_reg_float(lowering, instruction, single ? RISCV_FMUL_S : RISCV_FMUL_D); break;
    case IR_OP_FDIV: lower_reg_float(lowering, instruction, single ? RISCV_FDIV_S : RISCV_FDIV_D); break;
    case IR_OP_FNEG: lower_reg_float(lowering, instruction, single ? RISCV_FNEG_S : RISCV_FNEG_D); break;
    case IR_OP_CTZ: case IR_OP_CLZ: case IR_OP_POPCOUNT: case IR_OP_BSWAP:
        lower_bit_operation(lowering, instruction);
        break;
    case IR_OP_ATOMIC_LOAD: lower_atomic_load(lowering, instruction); break;
    case IR_OP_ATOMIC_STORE: lower_atomic_store(lowering, instruction); break;
    case IR_OP_ATOMIC_ADD:
    case IR_OP_ATOMIC_SUB:
    case IR_OP_ATOMIC_AND:
    case IR_OP_ATOMIC_OR:
    case IR_OP_ATOMIC_XOR:
    case IR_OP_ATOMIC_XCHG: lower_atomic_rmw(lowering, instruction); break;
    case IR_OP_CMPXCHG: lower_cmpxchg(lowering, instruction); break;
    case IR_OP_FENCE: lower_fence(lowering, instruction); break;
    case IR_OP_COPY:
        set_result(lowering, instruction,
                   riscv64_value(lowering, instruction->first, instruction->type));
        break;
    case IR_OP_SELECT: lower_select(lowering, instruction); break;
    case IR_OP_ALLOCA: lower_alloca(lowering, instruction, in_entry, RISCV_LEA, allocate_dynamic); break;
    case IR_OP_LOAD: lower_load(lowering, instruction); break;
    case IR_OP_STORE: lower_store(lowering, instruction); break;
    case IR_OP_TLSADDR: lower_tls_address(lowering, instruction); break;
    case IR_OP_MEMCPY:
    case IR_OP_MEMMOVE:
    case IR_OP_MEMSET: lower_memory_block(lowering, instruction); break;
    case IR_OP_FIELDPTR: set_result(lowering, instruction, field_pointer(lowering, instruction)); break;
    case IR_OP_ELEMPTR:
    case IR_OP_PTRADD: set_result(lowering, instruction, element_pointer(lowering, instruction)); break;
    case IR_OP_CALL: riscv64_call(lowering, instruction); break;
    case IR_OP_JMP: lower_jump(lowering, mir_pending_block(instruction->second)); break;
    case IR_OP_BR: lower_branch(lowering, instruction); break;
    case IR_OP_SWITCH: lower_switch(lowering, instruction, 64, branch_case); break;
    case IR_OP_RET: riscv64_return(lowering, instruction); break;
    case IR_OP_VASTART: riscv64_vastart(lowering, instruction); break;
    case IR_OP_VAARG: riscv64_vaarg(lowering, instruction); break;
    case IR_OP_ASM: riscv64_asm(lowering, instruction); break;
    case IR_OP_TRAP:
    case IR_OP_UNREACHABLE: lower_emit0(lowering, RISCV_UNIMP, 8); break;
    default:
        compile_error(lowering->compiler, lowering->line, "'%s' is not supported for riscv64 yet",
                      instruction->opcode < IR_OP_COUNT ? ir_opcodes[instruction->opcode].name : "unknown opcode");
        break;
    }
}

/* ---------------- function ---------------- */

void riscv64_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine) {
    Lowering lowering;
    lower_init(&lowering, compiler, symbol, machine, &riscv64_ops);
    riscv64_entry(&lowering);
    lower_blocks(&lowering, NULL, lower_instruction, NULL);
}
