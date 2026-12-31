/* AArch64 instruction selection. Extend narrow integers only where upper bits matter. */
#include <string.h>

#include "arm64_lower.h"

/* How a value is prepared for an operation that cares about bits above its
 * type's own width: RAW leaves them undefined (safe for add/sub/and/or/xor,
 * where only the low bits of the result are meaningful anyway), ZERO or
 * SIGN extend to the full computation width first. */
enum { EXT_RAW, EXT_ZERO, EXT_SIGN };

/* ---------------- symbol and pool addresses ---------------- */

/* ADRP supplies the page. A plain address adds the byte offset, while a
 * load folds the scaled offset into LDR. The literal pool aligns numbers to 8. */
static uint32_t page_value(Lowering *lowering, const char *name, uint8_t relocation, IrType load) {
    uint32_t base = lower_new_reg(lowering, MIR_INT);
    MirOperand label = {.kind = MIR_SYMBOL, .symbol = name, .relocation = relocation};
    lower_emit(lowering, ARM64_ADRP, 8, mir_reg(base), label);
    if (load == IR_VOID) {
        lower_emit(lowering, ARM64_ADD_LOW, 8, mir_reg(base), label);
        return base;
    }
    uint32_t result = load == IR_PTR ? base : lower_new_reg(lowering, MIR_FLOAT);
    MirOperand slot = mir_memory(base, 0);
    slot.symbol = name;
    slot.relocation = relocation;
    lower_emit(lowering, ARM64_LDR, load == IR_F32 ? 4 : 8, mir_reg(result), slot);
    return result;
}

/* Materialize loop literals once in the entry block. Bound the number of
 * long-lived registers and leave small integer moves local. */
static uint32_t literal(Lowering *lowering, const char *label, uint64_t value, IrType type) {
    uint32_t block = lowering->block, reg;
    bool cache = false;
    if (lowering->in_loop && (label || value > 65535)) {
        unsigned index;
        for (index = 0; index < lowering->arm64.literal_count; index++) {
            const Arm64Literal *entry = &lowering->arm64.literals[index];
            if (type == entry->type && value == entry->value &&
                (label ? entry->label && !strcmp(label, entry->label) : !entry->label)) return entry->reg;
        }
        cache = index < sizeof lowering->arm64.literals / sizeof *lowering->arm64.literals;
        if (cache) lowering->block = 0;
    }
    if (label) {
        reg = page_value(lowering, label, MIR_DIRECT, type);
    } else {
        reg = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, ARM64_MOV, 8, mir_reg(reg), mir_immediate((int64_t)value));
    }
    if (cache) lowering->arm64.literals[lowering->arm64.literal_count++] = (Arm64Literal){label, value, type, reg};
    lowering->block = block;
    return reg;
}

uint32_t arm64_number(Lowering *lowering, uint64_t value) {
    return literal(lowering, NULL, value, IR_VOID);
}

static uint32_t direct_address(Lowering *lowering, const char *label) {
    return literal(lowering, label, 0, IR_VOID);
}

uint32_t arm64_symbol_address(Lowering *lowering, const IrSymbol *symbol) {
    const char *name = asm_symbol_name(lowering->compiler, symbol->name);
    bool interposable = lowering->compiler->tls_model == ELF_TLS_GENERAL_DYNAMIC &&
                        ir_symbol_exported(symbol);
    if (lowering->compiler->windows)
        return symbol->flags & IR_SYMBOL_IMPORT ?
               page_value(lowering, asm_import_name(lowering->compiler, name), MIR_DIRECT, IR_PTR) :
               direct_address(lowering, name);
    return interposable || (symbol->flags & IR_SYMBOL_EXTERN) ?
           page_value(lowering, name, MIR_GOT, IR_PTR) : direct_address(lowering, name);
}

MirOperand arm64_symbol_target(Lowering *lowering, const char *name) {
    MirOperand operand = {0};
    operand.kind = MIR_SYMBOL;
    operand.symbol = asm_symbol_name(lowering->compiler, name);
    operand.relocation = MIR_DIRECT; /* a direct "bl name": the linker builds a PLT stub itself */
    return operand;
}

/* ---------------- values ---------------- */

uint32_t arm64_value(Lowering *lowering, IrOperand operand, IrType type) {
    const IrConstant *constant;
    uint64_t value;
    if (!ir_is_constant(operand)) return lowering->local_registers[operand];
    if (ir_type_is_float(type)) {
        uint32_t size = type == IR_F32 ? 4 : 8;
        double number = ir_constant(lowering->compiler->module, operand)->float_value;
        memcpy(&value, &number, sizeof value); /* Keep -0.0 in the pool. */
        if (!value) {
            uint32_t reg = lower_new_reg(lowering, MIR_FLOAT);
            lower_emit(lowering, ARM64_FZERO, 8, mir_reg(reg), (MirOperand){0});
            return reg;
        }
        return literal(lowering, pool_float(lowering->compiler, number, size), 0, type);
    }
    if (integer_constant(lowering->compiler, operand, &value)) return arm64_number(lowering, value);
    constant = ir_constant(lowering->compiler->module, operand);
    switch (constant->kind) {
    case IR_CONSTANT_SYMBOL:
        return arm64_symbol_address(lowering, ir_symbol_operand(lowering->compiler->module, operand));
    default:
        return direct_address(lowering, pool_string(lowering->compiler, constant));
    }
}

uint32_t arm64_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed,
                          int width) {
    uint32_t result;
    if (bits >= (uint32_t)(width * 8)) return source;
    if (bits == 8) {
        result = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, is_signed ? ARM64_SXTB : ARM64_UXTB, width, mir_reg(result),
                  mir_reg(source));
    } else if (bits == 16) {
        result = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, is_signed ? ARM64_SXTH : ARM64_UXTH, width, mir_reg(result),
                  mir_reg(source));
    } else if (bits == 32) {
        result = lower_new_reg(lowering, MIR_INT);
        /* Writing a word clears the high bits even when both registers coincide. */
        lower_emit(lowering, is_signed ? ARM64_SXTW : ARM64_UXTW, width, mir_reg(result),
                   mir_reg(source));
    } else if (!is_signed) { /* an odd width (e.g. i20): mask it */
        result = lower_immediate(lowering, ARM64_AND, width, source, (int64_t)((UINT64_C(1) << bits) - 1));
    } else { /* sign-extend an odd width with a shift pair */
        int shift = width * 8 - (int)bits;
        result = lower_immediate(lowering, ARM64_LSL, width, source, shift);
        result = lower_immediate(lowering, ARM64_ASR, width, result, shift);
    }
    return result;
}

uint32_t arm64_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed,
                        int width) {
    uint32_t bits = lower_bits(lowering, type);
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value))
        return arm64_number(lowering, ir_extend(value, bits, is_signed));
    return arm64_extend_reg(lowering, arm64_value(lowering, operand, type), bits, is_signed, width);
}

static uint32_t prepared_operand(Lowering *lowering, IrOperand operand, IrType type, int extension,
                                 int width) {
    if (extension == EXT_RAW) return arm64_value(lowering, operand, type);
    return arm64_extended(lowering, operand, type, extension == EXT_SIGN, width);
}

static uint32_t add_constant(Lowering *lowering, int opcode, int width, uint32_t left, uint64_t value) {
    if (arm64_fits_add_immediate(value))
        return lower_immediate(lowering, opcode, width, left, (int64_t)value);
    if (arm64_fits_add_immediate(0 - value))
        return lower_immediate(lowering, opcode == ARM64_ADD ? ARM64_SUB : ARM64_ADD, width, left,
                               (int64_t)(0 - value));
    return lower_binary_reg(lowering, opcode, width, left, arm64_number(lowering, value));
}

/* ---------------- memory ---------------- */

uint32_t arm64_address(Lowering *lowering, IrOperand pointer) {
    return arm64_value(lowering, pointer, IR_PTR);
}

static uint32_t load_at(Lowering *lowering, MirOperand address, uint64_t size, int reg_class) {
    uint32_t result = lower_new_reg(lowering, reg_class);
    int opcode = size == 1 ? ARM64_LDRB : size == 2 ? ARM64_LDRH : ARM64_LDR;
    lower_emit(lowering, opcode, size == 8 ? 8 : 4, mir_reg(result), address);
    return result;
}

static void store_at(Lowering *lowering, MirOperand address, uint32_t value, uint64_t size) {
    int opcode = size == 1 ? ARM64_STRB : size == 2 ? ARM64_STRH : ARM64_STR;
    lower_emit(lowering, opcode, size == 8 ? 8 : 4, address, mir_reg(value));
}

uint32_t arm64_load(Lowering *lowering, uint32_t address, uint64_t size, int reg_class) {
    return load_at(lowering, mir_memory(address, 0), size, reg_class);
}

void arm64_store(Lowering *lowering, uint32_t address, uint32_t value, uint64_t size) {
    store_at(lowering, mir_memory(address, 0), value, size);
}

void arm64_probe_stack(Lowering *lowering, uint32_t target) {
    MirInstruction *probe = lower_emit(lowering, ARM64_STACK_PROBE, 8, mir_reg(target), (MirOperand){0});
    probe->implicit_definitions = MIR_BIT(X16);
}

static void allocate_dynamic(Lowering *lowering, uint32_t result, uint32_t size, uint64_t align) {
    uint32_t address = lower_binary_reg(lowering, ARM64_SUB, 8, SP, size);
    lower_emit(lowering, ARM64_AND, 8, mir_reg(address), mir_immediate(-(int64_t)align));
    if (lowering->compiler->windows) arm64_probe_stack(lowering, address);
    lower_copy(lowering, SP, address);
    lower_copy(lowering, result, address);
}

static void lower_memory_block(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t arguments[3];
    lower_memory_arguments(lowering, instruction, arguments);
    arm64_call_libc(lowering, ir_opcodes[instruction->opcode].name, arguments);
}

static uint32_t field_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t base = arm64_value(lowering, instruction->first, IR_PTR);
    uint64_t offset = field_offset(lowering->compiler, instruction->type, instruction->extra);
    return offset ? add_constant(lowering, ARM64_ADD, 8, base, offset) : base;
}

static uint32_t element_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t element_size = instruction->opcode == IR_OP_PTRADD
                                ? 1
                                : lowering->compiler->layouts[instruction->type].size;
    uint32_t base = arm64_value(lowering, instruction->first, IR_PTR);
    MirOperand offset;
    uint64_t offset_value;

    if (!element_size) return base;
    if (integer_constant(lowering->compiler, instruction->second, &offset_value)) {
        uint64_t bytes = offset_value * element_size;
        return bytes ? add_constant(lowering, ARM64_ADD, 8, base, bytes) : base;
    }
    offset = mir_reg(arm64_value(lowering, instruction->second, IR_ISIZE));
    if (element_size & (element_size - 1))
        return lower_binary_operand(lowering, ARM64_MADD, 8, offset.reg,
                                    mir_reg_pair(arm64_number(lowering, element_size), base));
    for (; element_size > 1; element_size >>= 1) offset.shift++;
    return lower_binary_operand(lowering, ARM64_ADD, 8, base, offset);
}

/* ---------------- comparisons and select ---------------- */

const uint8_t arm64_conditions[] = {
    ARM64_EQ, ARM64_NE, ARM64_LT, ARM64_LE, ARM64_GT, ARM64_GE, ARM64_CC, ARM64_LS, ARM64_HI, ARM64_CS,
    ARM64_EQ, ARM64_NE, ARM64_GT, ARM64_GE, ARM64_GT, ARM64_GE, ARM64_VC, ARM64_VS
};

static MirOperand compare_constant(Lowering *lowering, uint64_t value) {
    if (arm64_fits_add_immediate(value)) return mir_immediate((int64_t)value);
    return mir_reg(arm64_number(lowering, value));
}

static int compare_flags(Lowering *lowering, const IrInstruction *instruction) {
    if (instruction->opcode >= IR_OP_FEQ) {
        lower_float_flags(lowering, instruction, ARM64_FCMP);
    } else {
        IrType type = instruction->type;
        bool sign = ir_signed_order(instruction->opcode);
        int width = lower_width(lowering, type);
        uint32_t left = arm64_extended(lowering, instruction->first, type, sign, width);
        uint64_t value;
        MirOperand right;
        if (integer_constant(lowering->compiler, instruction->second, &value))
            right = compare_constant(lowering, ir_extend(value, lower_bits(lowering, type), sign));
        else
            right = mir_reg(arm64_extended(lowering, instruction->second, type, sign, width));
        lower_emit(lowering, ARM64_CMP, width, mir_reg(left), right);
    }
    return arm64_conditions[instruction->opcode - IR_OP_EQ];
}

uint32_t arm64_flag_value(Lowering *lowering, int condition) {
    MirOperand none = {0};
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_CSET, 4, mir_reg(result), none)->condition = (uint8_t)condition;
    return result;
}

static void lower_compare(Lowering *lowering, const IrInstruction *instruction) {
    set_result(lowering, instruction, arm64_flag_value(lowering, compare_flags(lowering, instruction)));
}

static void test_bool(Lowering *lowering, IrOperand operand) {
    uint32_t value = arm64_value(lowering, operand, IR_I1);
    lower_emit(lowering, ARM64_TST, 4, mir_reg(value), mir_immediate(1));
}

static void select_on_flags(Lowering *lowering, const IrInstruction *instruction, int condition) {
    bool is_float = ir_type_is_float(instruction->type);
    int width = lower_width(lowering, instruction->type);
    uint32_t if_true = arm64_value(lowering, instruction->second, instruction->type);
    uint32_t if_false = arm64_value(lowering, instruction->third, instruction->type);
    uint32_t result = lower_new_reg(lowering, is_float ? MIR_FLOAT : MIR_INT);
    MirInstruction *select = lower_emit(lowering, is_float ? ARM64_FCSEL : ARM64_CSEL, width,
                                        mir_reg_pair(result, if_false), mir_reg(if_true));
    select->condition = (uint8_t)condition;
    set_result(lowering, instruction, result);
}

static void lower_select(Lowering *lowering, const IrInstruction *instruction) {
    test_bool(lowering, instruction->first);
    select_on_flags(lowering, instruction, ARM64_NE);
}

/* ---------------- arithmetic ---------------- */

static void lower_binary(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    IrType type = instruction->type;
    int width = lower_width(lowering, type);
    bool swap = opcode != ARM64_SUB && ir_is_constant(instruction->first);
    IrOperand right = swap ? instruction->first : instruction->second;
    uint32_t left = arm64_value(lowering, swap ? instruction->second : instruction->first, type);
    uint64_t value;
    bool constant = integer_constant(lowering->compiler, right, &value);
    uint32_t result;
    if (constant && (opcode == ARM64_ADD || opcode == ARM64_SUB)) {
        result = add_constant(lowering, opcode, width, left, ir_extend(value, lower_bits(lowering, type), true));
    } else if (constant && opcode != ARM64_MUL && arm64_logical_immediate(value, width)) {
        if (width == 4) value = (uint32_t)value;
        result = lower_immediate(lowering, opcode, width, left, (int64_t)value);
    } else {
        uint32_t reg = constant ? arm64_number(lowering, value) : arm64_value(lowering, right, type);
        result = lower_binary_reg(lowering, opcode, width, left, reg);
    }
    set_result(lowering, instruction, result);
}

static void lower_addsub_overflow(Lowering *lowering, const IrInstruction *instruction) {
    bool add = instruction->opcode == IR_OP_UADDOF || instruction->opcode == IR_OP_SADDOF;
    bool signed_math = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_SSUBOF;
    int width = lower_width(lowering, instruction->type);
    uint32_t padding = (uint32_t)(width * 8) - lower_bits(lowering, instruction->type);
    uint32_t left = arm64_value(lowering, instruction->first, instruction->type);
    uint32_t right = arm64_value(lowering, instruction->second, instruction->type);
    /* Put the declared sign and carry positions at the top of the register. */
    if (padding) {
        left = lower_immediate(lowering, ARM64_LSL, width, left, padding);
        right = lower_immediate(lowering, ARM64_LSL, width, right, padding);
    }
    lower_binary_reg(lowering, add ? ARM64_ADDS : ARM64_SUBS, width, left, right);
    set_result(lowering, instruction, arm64_flag_value(lowering, signed_math ? ARM64_VS : add ? ARM64_CS : ARM64_CC));
}

static void lower_shift(Lowering *lowering, const IrInstruction *instruction, int opcode,
                        int extension) {
    int width = lower_width(lowering, instruction->type);
    uint32_t shifted = prepared_operand(lowering, instruction->first, instruction->type, extension,
                                       width);
    uint32_t bits = lower_bits(lowering, instruction->type);
    MirOperand count;
    uint64_t amount;

    if (integer_constant(lowering->compiler, instruction->second, &amount)) {
        count = mir_immediate((int64_t)(amount & (uint64_t)(width * 8 - 1)));
    } else {
        uint32_t raw_count = arm64_value(lowering, instruction->second, instruction->type);
        /* the processor masks the count by the operand width's own bits: a
         * count type narrower than that must have its own upper bits cleared
         * first, the same reason x86_lower.c clears them for CL. */
        count = mir_reg(bits < 8 ? arm64_extend_reg(lowering, raw_count, bits, false, width) : raw_count);
    }
    set_result(lowering, instruction, lower_binary_operand(lowering, opcode, width, shifted, count));
}

static bool combine_binary(Lowering *lowering, const IrInstruction *first, const IrInstruction *binary) {
    IrType type = first->type;
    IrOperand other;
    int opcode;
    uint64_t count;
    if (first->opcode != IR_OP_MUL && first->opcode != IR_OP_SHL &&
        first->opcode != IR_OP_LSHR && first->opcode != IR_OP_ASHR) return false;
    if (!first->result || lowering->use_counts[first->result] != 1 || type != binary->type ||
        (type != IR_I32 && type != IR_I64 && type != IR_ISIZE)) return false;
    switch (binary->opcode) {
    case IR_OP_AND: opcode = ARM64_AND; break;
    case IR_OP_OR: opcode = ARM64_ORR; break;
    case IR_OP_XOR: opcode = ARM64_EOR; break;
    case IR_OP_ADD: opcode = ARM64_ADD; break;
    case IR_OP_SUB: opcode = ARM64_SUB; break;
    default: return false;
    }
    if (binary->second == first->result) other = binary->first;
    else if (binary->first == first->result && opcode != ARM64_SUB) other = binary->second;
    else return false;

    int width = lower_width(lowering, type);
    if (first->opcode == IR_OP_MUL) {
        if (opcode != ARM64_ADD && opcode != ARM64_SUB) return false;
        uint32_t left = arm64_value(lowering, first->first, type);
        uint32_t right = arm64_value(lowering, first->second, type);
        uint32_t addend = arm64_value(lowering, other, type);
        opcode = opcode == ARM64_ADD ? ARM64_MADD : ARM64_MSUB;
        set_result(lowering, binary, lower_binary_operand(lowering, opcode, width, left, mir_reg_pair(right, addend)));
    } else {
        if (!integer_constant(lowering->compiler, first->second, &count)) return false;
        uint32_t left = arm64_value(lowering, other, type);
        MirOperand right = mir_reg(arm64_value(lowering, first->first, type));
        uint8_t kind = first->opcode == IR_OP_LSHR ? ARM64_SHIFT_LSR :
                       first->opcode == IR_OP_ASHR ? ARM64_SHIFT_ASR : 0;
        count &= (uint64_t)(width * 8 - 1);
        if (count) right.shift = (uint8_t)(kind | count);
        set_result(lowering, binary, lower_binary_operand(lowering, opcode, width, left, right));
    }
    return true;
}

/* ---------------- bit counting and byte swapping ---------------- */

/* Reverse the value for a trailing-zero count. Remove the register padding
 * above the logical value from the count. */
static uint32_t count_zeros(Lowering *lowering, uint32_t value, uint32_t bits, bool leading) {
    int width = bits <= 32 ? 4 : 8;
    uint32_t padding = (uint32_t)width * 8 - bits;
    uint32_t scan = lower_new_reg(lowering, MIR_INT);
    if (!leading) {
        uint32_t reversed = lower_new_reg(lowering, MIR_INT);
        if (padding) value = lower_immediate(lowering, ARM64_LSL, width, value, padding);
        lower_emit(lowering, ARM64_RBIT, width, mir_reg(reversed), mir_reg(value));
        value = reversed;
    }
    lower_emit(lowering, ARM64_CLZ, width, mir_reg(scan), mir_reg(value));
    return padding ? lower_immediate(lowering, ARM64_SUB, width, scan, padding) : scan;
}

static uint32_t swap_bytes(Lowering *lowering, uint32_t value, uint32_t bits) {
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_REV, 8, mir_reg(result), mir_reg(value));
    if (bits != 64) /* the reverse above flipped all 8 bytes: bring the real ones down to the bottom */
        result = lower_immediate(lowering, ARM64_LSR, 8, result, 64 - bits);
    return result;
}

uint32_t arm64_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits) {
    switch (opcode) {
    case IR_OP_CLZ: case IR_OP_CTZ: return count_zeros(lowering, value, bits, opcode == IR_OP_CLZ);
    case IR_OP_POPCOUNT: return lower_popcount(lowering, value, bits <= 32 ? 4 : 8);
    default: return swap_bytes(lowering, value, bits);
    }
}

static void lower_bit_operation(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = lower_bits(lowering, instruction->type);
    int width = instruction->opcode == IR_OP_BSWAP ? 8 : lower_width(lowering, instruction->type);
    uint32_t value = arm64_extended(lowering, instruction->first, instruction->type, false, width);
    set_result(lowering, instruction, arm64_bit_operation_value(lowering, instruction->opcode, value, bits));
}

/* ---------------- conversions ---------------- */

static void lower_convert(Lowering *lowering, const IrInstruction *instruction) {
    IrType from = instruction->type, to = instruction->extra;
    uint32_t result, operand;
    int width;
    switch (instruction->opcode) {
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
        result = arm64_extended(lowering, instruction->first, from, instruction->opcode == IR_OP_SEXT,
                                lower_width(lowering, to));
        break;
    case IR_OP_INTTOPTR: result = arm64_extended(lowering, instruction->first, from, false, 8); break;
    case IR_OP_TRUNC:
    case IR_OP_PTRTOINT: result = arm64_value(lowering, instruction->first, from); break;
    case IR_OP_BITCAST:
        operand = arm64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, lower_class(to));
        width = lower_width(lowering, from);
        lower_emit(lowering, ARM64_FMOV, width, mir_reg(result), mir_reg(operand));
        break;
    case IR_OP_FPEXT:
    case IR_OP_FPTRUNC:
        operand = arm64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, MIR_FLOAT);
        lower_emit(lowering, to == IR_F64 ? ARM64_FCVT_FPEXT : ARM64_FCVT_FPTRUNC,
                   to == IR_F64 ? 8 : 4, mir_reg(result), mir_reg(operand));
        break;
    case IR_OP_SITOFP:
    case IR_OP_UITOFP: {
        bool is_signed = instruction->opcode == IR_OP_SITOFP;
        uint32_t source_bits = lower_bits(lowering, from);
        int source_width = source_bits <= 32 ? 4 : 8;
        int opcode;
        operand = arm64_extended(lowering, instruction->first, from, is_signed, source_width);
        result = lower_new_reg(lowering, MIR_FLOAT);
        opcode = to == IR_F32 ? (is_signed ? ARM64_SCVTF32 : ARM64_UCVTF32)
                              : (is_signed ? ARM64_SCVTF64 : ARM64_UCVTF64);
        lower_emit(lowering, opcode, source_width, mir_reg(result), mir_reg(operand));
        break;
    }
    default: { /* fptosi, fptoui: rounds toward zero, matching the IR's own semantics */
        bool is_signed = instruction->opcode == IR_OP_FPTOSI;
        int dest_width = lower_width(lowering, to);
        int opcode;
        operand = arm64_value(lowering, instruction->first, from);
        result = lower_new_reg(lowering, MIR_INT);
        opcode = from == IR_F32 ? (is_signed ? ARM64_FCVTZS_F32 : ARM64_FCVTZU_F32)
                                : (is_signed ? ARM64_FCVTZS_F64 : ARM64_FCVTZU_F64);
        lower_emit(lowering, opcode, dest_width, mir_reg(result), mir_reg(operand));
        break;
    }
    }
    set_result(lowering, instruction, result);
}

/* ---------------- memory access and addresses ---------------- */

static void lower_access(Lowering *lowering, const IrInstruction *instruction, MirOperand address) {
    Compiler *compiler = lowering->compiler;
    IrType type = instruction->type;
    const IrTypeInfo *info = &compiler->module->types.data[type];
    uint64_t size = compiler->layouts[type].size;
    if (instruction->opcode == IR_OP_LOAD) {
        set_result(lowering, instruction, load_at(lowering, address, size, lower_class(type)));
        return;
    }
    uint32_t value = arm64_value(lowering, instruction->first, type);
    if (info->kind == IR_KIND_INT && info->bits < size * 8)
        value = arm64_extend_reg(lowering, value, info->bits, false, size <= 4 ? 4 : 8);
    store_at(lowering, address, value, size);
}

/* A single adjacent use needs neither an address register nor a lifetime
 * analysis. A register index can scale by one byte or the access width. */
static bool combine_access(Lowering *lowering, const IrInstruction *ptr, const IrInstruction *ext) {
    Compiler *compiler = lowering->compiler;
    const IrInstruction *access = ptr + 1;
    if (ext && (ptr->opcode == IR_OP_FIELDPTR || ptr->second != ext->result)) return false;
    if (ptr->opcode != IR_OP_PTRADD && ptr->opcode != IR_OP_ELEMPTR && ptr->opcode != IR_OP_FIELDPTR)
        return false;
    if ((access->opcode != IR_OP_LOAD && access->opcode != IR_OP_STORE) ||
        !ptr->result || ptr->result != (access->opcode == IR_OP_LOAD ? access->first : access->second) ||
        lowering->use_counts[ptr->result] != 1 || wide_integer_bits(compiler, access->type))
        return false;

    uint64_t size = compiler->layouts[access->type].size;
    uint8_t scale = size == 8 ? 3 : size == 4 ? 2 : size == 2 ? 1 : 0;
    uint64_t stride = ptr->opcode == IR_OP_ELEMPTR ? compiler->layouts[ptr->type].size : 1;
    uint64_t offset;
    MirOperand address = mir_memory(MIR_NO_REG, 0);
    if (ptr->opcode == IR_OP_FIELDPTR)
        address.immediate = (int64_t)field_offset(compiler, ptr->type, ptr->extra);
    else if (integer_constant(compiler, ptr->second, &offset))
        address.immediate = (int64_t)(offset * stride);
    else {
        if (stride != 1 && stride != size) return false;
        if (ext) {
            address.index = arm64_value(lowering, ext->first, IR_I32);
            address.scale = ext->opcode == IR_OP_SEXT ? ARM64_INDEX_SXTW : ARM64_INDEX_UXTW;
        } else {
            address.index = arm64_value(lowering, ptr->second, IR_ISIZE);
            address.scale = ARM64_INDEX_LSL;
        }
        if (stride != 1) address.shift = scale;
    }
    if (!arm64_unscaled_offset(address.immediate) && !arm64_scaled_offset(address.immediate, scale))
        return false;
    address.reg = arm64_address(lowering, ptr->first);
    lower_access(lowering, access, address);
    return true;
}

/* ---------------- atomics ---------------- */

static bool order_needs_acquire(int order) {
    return order == IR_ORDER_ACQUIRE || order == IR_ORDER_ACQREL || order == IR_ORDER_SEQCST;
}

static bool order_needs_release(int order) {
    return order == IR_ORDER_RELEASE || order == IR_ORDER_ACQREL || order == IR_ORDER_SEQCST;
}

/* the exclusive-load opcode matching a byte count and whether this order needs
 * acquire semantics; same shape as arm64_load's own size switch. */
static int exclusive_load_opcode(uint64_t size, bool acquire) {
    if (size == 1) return acquire ? ARM64_LDAXRB : ARM64_LDXRB;
    if (size == 2) return acquire ? ARM64_LDAXRH : ARM64_LDXRH;
    return acquire ? ARM64_LDAXR : ARM64_LDXR;
}

static int exclusive_store_opcode(uint64_t size, bool release) {
    if (size == 1) return release ? ARM64_STLXRB : ARM64_STXRB;
    if (size == 2) return release ? ARM64_STLXRH : ARM64_STXRH;
    return release ? ARM64_STLXR : ARM64_STXR;
}

static void lower_atomic_load(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = arm64_address(lowering, instruction->first);
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    int reg_class = lower_class(instruction->type);
    uint32_t result;
    /* relaxed needs nothing beyond the plain load arm64_load already builds; any
     * stronger order needs the non-exclusive load-acquire form instead. */
    if (!order_needs_acquire(instruction->mode)) {
        set_result(lowering, instruction, arm64_load(lowering, address, size, reg_class));
        return;
    }
    result = lower_new_reg(lowering, reg_class);
    lower_emit(lowering, size == 1 ? ARM64_LDARB : size == 2 ? ARM64_LDARH : ARM64_LDAR,
              size == 8 ? 8 : 4, mir_reg(result), mir_memory(address, 0));
    set_result(lowering, instruction, result);
}

static void lower_atomic_store(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = arm64_address(lowering, instruction->second);
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t value = arm64_value(lowering, instruction->first, instruction->type);
    if (!order_needs_release(instruction->mode)) {
        arm64_store(lowering, address, value, size);
        return;
    }
    lower_emit(lowering, size == 1 ? ARM64_STLRB : size == 2 ? ARM64_STLRH : ARM64_STLR,
              size == 8 ? 8 : 4, mir_memory(address, 0), mir_reg(value));
}

static void lower_fence(Lowering *lowering, const IrInstruction *instruction) {
    (void)instruction; /* relaxed is the only order with nothing to emit, and the
                        * verifier already rejects a relaxed fence; every other order
                        * gets the same full barrier (see the note above ARM64_DMB). */
    lower_emit0(lowering, ARM64_DMB, 0);
}

/* Use physical registers between the exclusive load and store so register
 * allocation cannot insert memory accesses into the reservation window. */
static void lower_atomic_rmw(Lowering *lowering, const IrInstruction *instruction, int alu_opcode) {
    int width = lower_width(lowering, instruction->type);
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    uint32_t address = arm64_address(lowering, instruction->first);
    uint32_t value = arm64_value(lowering, instruction->second, instruction->type);
    bool acquire = order_needs_acquire(instruction->mode), release = order_needs_release(instruction->mode);
    int load_opcode = exclusive_load_opcode(size, acquire);
    int store_opcode = exclusive_store_opcode(size, release);
    uint32_t retry_block = lower_new_block(lowering), done_block = lower_new_block(lowering);
    uint32_t attempt = X1;

    lower_copy(lowering, X0, address);
    lower_copy(lowering, X1, value);
    lower_jump(lowering, (int64_t)retry_block);
    lowering->block = retry_block;
    lower_emit(lowering, load_opcode, width, mir_reg(X3), mir_memory(X0, 0));
    if (alu_opcode >= 0) {
        attempt = X2;
        lower_copy(lowering, attempt, X3);
        lower_emit(lowering, alu_opcode, width, mir_reg(attempt), mir_reg(X1));
    }
    lower_emit(lowering, store_opcode, width, mir_memory(X0, 0), mir_reg(attempt));
    lower_emit(lowering, ARM64_CMP, 4, mir_reg(X16), mir_reg(arm64_number(lowering, 0)));
    lower_flag_branch(lowering, ARM64_NE, (int64_t)retry_block, (int64_t)done_block);

    lowering->block = done_block;
    set_result(lowering, instruction, X3);
}

static void lower_cmpxchg(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t size = lower_bits(lowering, instruction->type) / 8;
    int width = size == 8 ? 8 : 4;
    uint32_t address = arm64_address(lowering, instruction->first);
    uint32_t expected = size < 4
        ? arm64_extended(lowering, instruction->second, instruction->type, false, 4)
        : arm64_value(lowering, instruction->second, instruction->type);
    uint32_t new_value = arm64_value(lowering, instruction->third, instruction->type);
    bool acquire = order_needs_acquire(instruction->mode), release = order_needs_release(instruction->mode);
    int load_opcode = exclusive_load_opcode(size, acquire);
    int store_opcode = exclusive_store_opcode(size, release);
    uint32_t retry_block = lower_new_block(lowering), store_block = lower_new_block(lowering),
             mismatch_block = lower_new_block(lowering), done_block = lower_new_block(lowering);

    lower_copy(lowering, X0, address);
    lower_copy(lowering, X1, expected);
    lower_copy(lowering, X2, new_value);
    lower_jump(lowering, (int64_t)retry_block);

    lowering->block = retry_block;
    lower_emit(lowering, load_opcode, width, mir_reg(X3), mir_memory(X0, 0));
    lower_emit(lowering, ARM64_CMP, width, mir_reg(X3), mir_reg(X1));
    lower_flag_branch(lowering, ARM64_NE, (int64_t)mismatch_block, (int64_t)store_block);

    lowering->block = store_block;
    lower_emit(lowering, store_opcode, width, mir_memory(X0, 0), mir_reg(X2));
    lower_emit(lowering, ARM64_CMP, 4, mir_reg(X16), mir_reg(arm64_number(lowering, 0)));
    /* lost the reservation despite the values matching: nothing was written, retry
     * from the top rather than reporting a mismatch that never really happened. */
    lower_flag_branch(lowering, ARM64_NE, (int64_t)retry_block, (int64_t)done_block);

    lowering->block = mismatch_block;
    /* the values genuinely differed: nothing to store, but the monitor this block's
     * own load-exclusive armed is released properly instead of left set. */
    lower_emit0(lowering, ARM64_CLREX, 0);
    lower_jump(lowering, (int64_t)done_block);

    lowering->block = done_block;
    set_result(lowering, instruction, X3);
}

/* Use a TLS descriptor for shared-library code, where a module may be loaded
 * after its thread's static TLS area is allocated. Executables use Local Exec
 * for their definitions and Initial Exec for imported TLS. */
static void lower_tls_address(Lowering *lowering, const IrInstruction *instruction) {
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    uint32_t base;
    MirOperand none = {0}, label = {0};
    label.kind = MIR_SYMBOL;
    label.symbol = symbol->name;
    if (lowering->compiler->windows) {
        uint32_t table = lower_new_reg(lowering, MIR_INT);
        uint32_t index = arm64_load(lowering, direct_address(lowering, "_tls_index"), 4, MIR_INT);
        uint32_t offset = lower_immediate(lowering, ARM64_LSL, 8, index, 3);
        lower_emit(lowering, ARM64_LDR, 8, mir_reg(table), mir_memory(X18, 88)); /* TEB.ThreadLocalStoragePointer */
        base = arm64_load(lowering, lower_binary_reg(lowering, ARM64_ADD, 8, table, offset), 8, MIR_INT);
        lower_emit(lowering, ARM64_ADD_TPREL_HIGH, 8, mir_reg(base), label);
        lower_emit(lowering, ARM64_ADD_TPREL_LOW, 8, mir_reg(base), label);
        set_result(lowering, instruction, base);
        return;
    }
    if (lowering->compiler->macos) {
        uint32_t descriptor = page_value(lowering, asm_symbol_name(lowering->compiler, symbol->name), MIR_TLVP, IR_PTR);
        uint32_t resolver = arm64_load(lowering, descriptor, 8, MIR_INT);
        lower_copy(lowering, X0, descriptor);
        arm64_emit_call(lowering, mir_reg(resolver), MIR_BIT(X0));
        set_result(lowering, instruction, X0);
        return;
    }
    base = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_MRS_TPIDR, 8, mir_reg(base), none);
    if (lowering->compiler->tls_model == ELF_TLS_GENERAL_DYNAMIC) {
        MirInstruction *resolver = lower_emit(lowering, ARM64_TLS_DESC, 8, label, none);
        /* The resolver preserves the other registers. The call sequence uses x1. */
        resolver->implicit_definitions = MIR_BIT(X0) | MIR_BIT(X1) | MIR_BIT(LR);
        base = lower_binary_reg(lowering, ARM64_ADD, 8, base, X0);
    } else if (symbol->flags & IR_SYMBOL_EXTERN) {
        uint32_t offset = page_value(lowering, symbol->name, MIR_GOTTPOFF, IR_PTR);
        base = lower_binary_reg(lowering, ARM64_ADD, 8, base, offset);
    } else {
        lower_emit(lowering, ARM64_ADD_TPREL_HIGH, 8, mir_reg(base), label);
        lower_emit(lowering, ARM64_ADD_TPREL_LOW, 8, mir_reg(base), label);
    }
    set_result(lowering, instruction, base);
}

/* ---------------- branches ---------------- */

static void branch_case(Lowering *lowering, uint32_t value, uint32_t bits,
                        uint64_t low, uint64_t span, int64_t target) {
    int width = bits <= 32 ? 4 : 8;
    if (span && low) {
        value = add_constant(lowering, ARM64_SUB, width, value, ir_extend(low, bits, true));
        value = arm64_extend_reg(lowering, value, bits, false, width);
    }
    lower_emit(lowering, ARM64_CMP, width, mir_reg(value), compare_constant(lowering, span ? span : low));
    lower_branch_out(lowering, span ? ARM64_LS : ARM64_EQ, target);
}

/* ---------------- instruction dispatch ---------------- */

static void lower_instruction(Lowering *lowering, const IrInstruction *instruction, bool in_entry) {
    if (lowering->compiler->wide_integer && lower_wide(lowering, instruction)) return;
    if (ir_is_comparison(instruction->opcode)) lower_compare(lowering, instruction);
    else if (ir_is_cast(instruction->opcode)) lower_convert(lowering, instruction);
    else switch (instruction->opcode) {
    case IR_OP_ADD: lower_binary(lowering, instruction, ARM64_ADD); break;
    case IR_OP_SUB: lower_binary(lowering, instruction, ARM64_SUB); break;
    case IR_OP_MUL: lower_binary(lowering, instruction, ARM64_MUL); break;
    case IR_OP_SADDOF: case IR_OP_UADDOF:
    case IR_OP_SSUBOF: case IR_OP_USUBOF: lower_addsub_overflow(lowering, instruction); break;
    case IR_OP_SMULH: case IR_OP_UMULH:
    case IR_OP_SMULOF: case IR_OP_UMULOF: lower_word_product(lowering, instruction); break;
    case IR_OP_AND: lower_binary(lowering, instruction, ARM64_AND); break;
    case IR_OP_OR: lower_binary(lowering, instruction, ARM64_ORR); break;
    case IR_OP_XOR: lower_binary(lowering, instruction, ARM64_EOR); break;
    case IR_OP_SHL: lower_shift(lowering, instruction, ARM64_LSL, EXT_RAW); break;
    case IR_OP_LSHR: lower_shift(lowering, instruction, ARM64_LSR, EXT_ZERO); break;
    case IR_OP_ASHR: lower_shift(lowering, instruction, ARM64_ASR, EXT_SIGN); break;
    case IR_OP_FADD: lower_reg_float(lowering, instruction, ARM64_FADD); break;
    case IR_OP_FSUB: lower_reg_float(lowering, instruction, ARM64_FSUB); break;
    case IR_OP_FMUL: lower_reg_float(lowering, instruction, ARM64_FMUL); break;
    case IR_OP_FDIV: lower_reg_float(lowering, instruction, ARM64_FDIV); break;
    case IR_OP_FNEG: lower_reg_float(lowering, instruction, ARM64_FNEG); break;
    case IR_OP_CTZ: case IR_OP_CLZ: case IR_OP_POPCOUNT: case IR_OP_BSWAP:
        lower_bit_operation(lowering, instruction);
        break;
    case IR_OP_ATOMIC_LOAD: lower_atomic_load(lowering, instruction); break;
    case IR_OP_ATOMIC_STORE: lower_atomic_store(lowering, instruction); break;
    case IR_OP_ATOMIC_ADD: lower_atomic_rmw(lowering, instruction, ARM64_ADD); break;
    case IR_OP_ATOMIC_SUB: lower_atomic_rmw(lowering, instruction, ARM64_SUB); break;
    case IR_OP_ATOMIC_AND: lower_atomic_rmw(lowering, instruction, ARM64_AND); break;
    case IR_OP_ATOMIC_OR: lower_atomic_rmw(lowering, instruction, ARM64_ORR); break;
    case IR_OP_ATOMIC_XOR: lower_atomic_rmw(lowering, instruction, ARM64_EOR); break;
    case IR_OP_ATOMIC_XCHG: lower_atomic_rmw(lowering, instruction, -1); break;
    case IR_OP_CMPXCHG: lower_cmpxchg(lowering, instruction); break;
    case IR_OP_FENCE: lower_fence(lowering, instruction); break;
    case IR_OP_COPY:
        set_result(lowering, instruction, arm64_value(lowering, instruction->first, instruction->type));
        break;
    case IR_OP_SELECT: lower_select(lowering, instruction); break;
    case IR_OP_ALLOCA: lower_alloca(lowering, instruction, in_entry, allocate_dynamic); break;
    case IR_OP_LOAD: case IR_OP_STORE: {
        IrOperand ptr = instruction->opcode == IR_OP_LOAD ? instruction->first : instruction->second;
        /* In a loop the address itself may be cached. Elsewhere ADRP + LDR
         * suffices for a local pointer aligned to the scaled relocation. */
        if (instruction->opcode == IR_OP_LOAD && instruction->type == IR_PTR && !lowering->in_loop) {
            Compiler *compiler = lowering->compiler;
            const IrSymbol *s = ir_symbol_operand(compiler->module, ptr);
            if (s && s->kind == IR_SYMBOL_DATA && !s->flags && s->type == IR_PTR &&
                !s->section && (!s->align || s->align >= 8)) {
                const char *name = asm_symbol_name(compiler, s->name);
                set_result(lowering, instruction, page_value(lowering, name, MIR_DIRECT, IR_PTR));
                break;
            }
        }
        lower_access(lowering, instruction, mir_memory(arm64_address(lowering, ptr), 0));
        break;
    }
    case IR_OP_TLSADDR: lower_tls_address(lowering, instruction); break;
    case IR_OP_MEMCPY:
    case IR_OP_MEMMOVE:
    case IR_OP_MEMSET: lower_memory_block(lowering, instruction); break;
    case IR_OP_FIELDPTR: set_result(lowering, instruction, field_pointer(lowering, instruction)); break;
    case IR_OP_ELEMPTR:
    case IR_OP_PTRADD: set_result(lowering, instruction, element_pointer(lowering, instruction)); break;
    case IR_OP_CALL: arm64_call(lowering, instruction); break;
    case IR_OP_BR:
        test_bool(lowering, instruction->first);
        lower_flag_branch(lowering, ARM64_NE, mir_pending_block(instruction->second),
                          mir_pending_block(instruction->third));
        break;
    case IR_OP_SWITCH: lower_switch(lowering, instruction, 32, branch_case); break;
    case IR_OP_RET: arm64_return(lowering, instruction); break;
    case IR_OP_VASTART: arm64_vastart(lowering, instruction); break;
    case IR_OP_VAARG: arm64_vaarg(lowering, instruction); break;
    case IR_OP_ASM: arm64_asm(lowering, instruction); break;
    case IR_OP_TRAP:
    case IR_OP_UNREACHABLE: lower_emit0(lowering, ARM64_UDF, 8); break;
    default:
        compile_error(lowering->compiler, lowering->line, "'%s' is not supported for aarch64 yet",
                      instruction->opcode < IR_OP_COUNT ? ir_opcodes[instruction->opcode].name : "unknown opcode");
        break;
    }
}

static bool conditional_increment(Lowering *lowering, const IrInstruction *comparison,
                                  const IrInstruction *add, const IrInstruction *select) {
    uint64_t amount;
    int condition, width;
    uint32_t base, result;
    if (add->opcode != IR_OP_ADD || !add->result || lowering->use_counts[add->result] != 1 ||
        !integer_constant(lowering->compiler, add->second, &amount) || amount != 1) return false;
    bool increment_true = select->second == add->result && select->third == add->first;
    bool increment_false = select->third == add->result && select->second == add->first;
    if (!increment_true && !increment_false) return false;
    base = arm64_value(lowering, add->first, add->type);
    width = lower_width(lowering, add->type);
    condition = compare_flags(lowering, comparison);
    result = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_CINC, width, mir_reg(result), mir_reg(base))->condition =
        (uint8_t)(increment_true ? condition : condition ^ 1);
    set_result(lowering, select, result);
    return true;
}

static uint32_t combine_instructions(Lowering *lowering, uint32_t block_index,
                                     const IrInstruction *instruction, uint32_t remaining) {
    if (combine_binary(lowering, instruction, instruction + 1) ||
        combine_access(lowering, instruction, NULL)) return 2;
    if (remaining > 2 && (instruction->opcode == IR_OP_SEXT || instruction->opcode == IR_OP_ZEXT) &&
        instruction->type == IR_I32 && instruction->extra == IR_ISIZE && instruction->result &&
        lowering->use_counts[instruction->result] == 1 &&
        combine_access(lowering, instruction + 1, instruction)) return 3;
    if (lower_scalar_comparison(lowering, instruction)) {
        const IrInstruction *next = instruction + 1;
        uint32_t use_count = lowering->use_counts[instruction->result];
        if (use_count == 1 &&
            lower_comparison_branch(lowering, block_index, instruction, remaining, compare_flags))
            return remaining;
        bool intervening = remaining > 2 && lower_can_delay_comparison(instruction, next);
        const IrInstruction *select = intervening ? next + 1 : next;
        bool pair = use_count == 2 && select->result != instruction->result &&
                    select + 1 < instruction + remaining &&
                    lower_selects(lowering, select + 1, instruction->result);
        if ((use_count == 1 || pair) && lower_selects(lowering, select, instruction->result)) {
            if (!intervening || pair || !conditional_increment(lowering, instruction, next, select)) {
                if (intervening) lower_instruction(lowering, next, false);
                int condition = compare_flags(lowering, instruction);
                select_on_flags(lowering, select, condition);
                if (pair) select_on_flags(lowering, select + 1, condition);
            }
            return 2 + (uint32_t)intervening + (uint32_t)pair;
        }
    }
    return 0;
}

/* ---------------- function ---------------- */

/* Mark the layout interval spanned by each backwards edge. This only guides
 * caching, so it is safe to include blocks outside the actual loop body. */
static uint32_t *loop_ends(const IrFunction *function, Arena *arena) {
    uint32_t block, edge;
    uint32_t *ends = arena_alloc(arena, (size_t)function->blocks.length * sizeof *ends);
    for (block = 0; block < function->blocks.length; block++) {
        const IrInstruction *end = ir_terminator(&function->blocks.data[block]);
        for (edge = 0; edge < ir_successor_count(end); edge++) {
            uint32_t target = ir_successor(function, end, edge);
            if (target <= block) ends[target] = block + 1;
        }
    }
    return ends;
}

void arm64_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine) {
    Lowering lowering;
    lower_init(&lowering, compiler, symbol, machine, &arm64_ops);
    lower_count_locals(&lowering, COUNT_USES);
    arm64_entry(&lowering);
    lower_blocks(&lowering, loop_ends(symbol->function, &machine->arena), lower_instruction, combine_instructions);
}
