/* Translates an IR function into x86-64 instructions over virtual registers.
 *
 * A local value of the IR is one virtual register. The upper bits of narrow
 * integers are undefined: only operations that care about them extend. */
#include "x86_lower.h"
#include "object/bytes.h"

/* ---------------- instructions and registers ---------------- */

uint32_t x86_number(Lowering *lowering, uint64_t value, int width) {
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    if (width == 4) value &= 0xffffffffu;
    if (value <= 0xffffffffu) /* a 32-bit write clears the upper half */
        lower_emit(lowering, X86_MOV, 4, mir_reg(reg), mir_immediate((int64_t)value));
    else if (fits_signed_field(value, 32))
        lower_emit(lowering, X86_MOV, 8, mir_reg(reg), mir_immediate((int64_t)value));
    else
        lower_emit(lowering, X86_MOVABS, 8, mir_reg(reg), mir_immediate((int64_t)value));
    return reg;
}

/* ---------------- symbol addresses ---------------- */

static MirOperand symbol_memory(const char *symbol, int relocation) {
    MirOperand operand = mir_memory(MIR_NO_REG, 0);
    operand.symbol = symbol;
    operand.relocation = (uint8_t)relocation;
    return operand;
}

/* Whether a symbol can be addressed directly, relative to the code. */
static bool direct(const Lowering *lowering, const IrSymbol *symbol) {
    if (lowering->compiler->windows) return !(symbol->flags & IR_SYMBOL_IMPORT);
    return !(symbol->flags & IR_SYMBOL_EXTERN);
}

static uint32_t symbol_address(Lowering *lowering, const IrSymbol *symbol) {
    const char *name = asm_symbol_name(lowering->compiler, symbol->name);
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    if (direct(lowering, symbol))
        lower_emit(lowering, X86_LEA, 8, mir_reg(reg), symbol_memory(name, MIR_DIRECT));
    else if (lowering->compiler->windows)
        lower_emit(lowering, X86_MOV, 8, mir_reg(reg),
                 symbol_memory(asm_import_name(lowering->compiler, name), MIR_DIRECT));
    else
        lower_emit(lowering, X86_MOV, 8, mir_reg(reg), symbol_memory(name, MIR_GOT));
    return reg;
}

MirOperand x86_symbol_target(Lowering *lowering, const IrSymbol *symbol, bool through_got) {
    MirOperand operand = {0};
    const char *name = asm_symbol_name(lowering->compiler, symbol->name);
    if (lowering->compiler->windows && (symbol->flags & IR_SYMBOL_IMPORT))
        return symbol_memory(asm_import_name(lowering->compiler, name), MIR_DIRECT);
    if (!lowering->compiler->windows && through_got) return symbol_memory(name, MIR_GOT);
    operand.kind = MIR_SYMBOL;
    operand.symbol = name;
    operand.relocation = lowering->compiler->windows ? MIR_DIRECT : MIR_PLT;
    return operand;
}

/* ---------------- values ---------------- */

static uint32_t address_of_label(Lowering *lowering, const char *label) {
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, X86_LEA, 8, mir_reg(reg), symbol_memory(label, MIR_DIRECT));
    return reg;
}

static uint32_t float_constant(Lowering *lowering, double value, int size) {
    uint32_t reg = lower_new_reg(lowering, MIR_FLOAT);
    const char *label = pool_float(lowering->compiler, value, (uint32_t)size);
    lower_emit(lowering, X86_FMOV, size, mir_reg(reg), symbol_memory(label, MIR_DIRECT));
    return reg;
}

uint32_t x86_value(Lowering *lowering, IrOperand operand, IrType type) {
    const IrConstant *constant;
    uint64_t value;
    if (!ir_is_constant(operand)) return lowering->local_registers[operand];
    if (integer_constant(lowering->compiler, operand, &value))
        return x86_number(lowering, value, lower_width(lowering, type));
    constant = ir_constant(lowering->compiler->module, operand);
    switch (constant->kind) {
    case IR_CONSTANT_FLOAT:
        return float_constant(lowering, constant->float_value, type == IR_F32 ? 4 : 8);
    case IR_CONSTANT_SYMBOL:
        return symbol_address(lowering, ir_symbol_operand(lowering->compiler->module, operand));
    default:
        return address_of_label(lowering, pool_string(lowering->compiler, constant));
    }
}

uint32_t x86_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed,
                        int width) {
    uint32_t result;
    int shift = width * 8 - (int)bits;
    if (shift <= 0) return source;
    result = lower_new_reg(lowering, MIR_INT);
    if (bits == 8) {
        lower_emit(lowering, is_signed ? X86_MOVSX8 : X86_MOVZX8, is_signed ? width : 4,
                 mir_reg(result), mir_reg(source));
    } else if (bits == 16) {
        lower_emit(lowering, is_signed ? X86_MOVSX16 : X86_MOVZX16, is_signed ? width : 4,
                 mir_reg(result), mir_reg(source));
    } else if (bits == 32) {
        lower_emit(lowering, is_signed ? X86_MOVSX32 : X86_ZEXT32, 8, mir_reg(result),
                 mir_reg(source));
    } else if (!is_signed && bits < 32) {
        return lower_two_address(lowering, X86_AND, 4, source, mir_immediate(((int64_t)1 << bits) - 1));
    } else {
        result = lower_two_address(lowering, X86_SHL, width, source, mir_immediate(shift));
        lower_emit(lowering, is_signed ? X86_SAR : X86_SHR, width, mir_reg(result),
                 mir_immediate(shift));
    }
    return result;
}

uint32_t x86_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed,
                      int width) {
    uint32_t bits = lower_bits(lowering, type);
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value))
        return x86_number(lowering, ir_extend(value, bits, is_signed), width);
    return x86_extend_reg(lowering, x86_value(lowering, operand, type), bits, is_signed, width);
}

enum { RAW, ZERO, SIGN }; /* how to prepare the upper bits of an operand */

static uint32_t operand_reg(Lowering *lowering, IrOperand operand, IrType type, int extension,
                            int width) {
    return extension == RAW ? x86_value(lowering, operand, type)
                            : x86_extended(lowering, operand, type, extension == SIGN, width);
}

static MirOperand integer_operand(Lowering *lowering, uint64_t value, int width) {
    if (width <= 4 || fits_signed_field(value, 32))
        return mir_immediate((int32_t)(uint32_t)value);
    return mir_reg(x86_number(lowering, value, 8));
}

/* Second operand: an immediate if it fits into the instruction. */
static MirOperand second_operand(Lowering *lowering, IrOperand operand, IrType type, int extension,
                                 int width) {
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value)) {
        if (extension != RAW)
            value = ir_extend(value, lower_bits(lowering, type), extension == SIGN);
        return integer_operand(lowering, value, width);
    }
    return mir_reg(operand_reg(lowering, operand, type, extension, width));
}

/* ---------------- memory ---------------- */

MirOperand x86_at(MirOperand memory, uint64_t offset) {
    memory.immediate += (int64_t)offset;
    return memory;
}

/* Slot addresses and folded operands never coexist for a single definition.
 * Keep one table and skip it entirely for functions without either. */
void x86_save_address(Lowering *lowering, IrOperand local, MirOperand address) {
    if (!lowering->x86.addresses) {
        size_t count = lowering->function->locals.length;
        lowering->x86.addresses = arena_alloc(&lowering->machine->arena, count * sizeof address);
    }
    lowering->x86.addresses[local] = address;
}

MirOperand x86_address(Lowering *lowering, IrOperand pointer) {
    MirOperand *addresses = lowering->x86.addresses;
    if (addresses && !ir_is_constant(pointer) && addresses[pointer].kind != MIR_EMPTY)
        return addresses[pointer];
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, pointer);
    if (symbol && direct(lowering, symbol))
        return symbol_memory(asm_symbol_name(lowering->compiler, symbol->name), MIR_DIRECT);
    return mir_memory(x86_value(lowering, pointer, IR_PTR), 0);
}

uint32_t x86_lea(Lowering *lowering, MirOperand memory) {
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, X86_LEA, 8, mir_reg(reg), memory);
    return reg;
}

static uint64_t piece(uint64_t count) {
    return count >= 8 ? 8 : count >= 4 ? 4 : count >= 2 ? 2 : 1;
}

uint32_t x86_load_bytes(Lowering *lowering, MirOperand memory, uint64_t size) {
    uint64_t piece_size = piece(size);
    uint32_t result = lower_new_reg(lowering, MIR_INT), high;
    if (piece_size == 1)
        lower_emit(lowering, X86_MOVZX8, 4, mir_reg(result), memory);
    else if (piece_size == 2)
        lower_emit(lowering, X86_MOVZX16, 4, mir_reg(result), memory);
    else
        lower_emit(lowering, X86_MOV, (int)piece_size, mir_reg(result), memory);
    if (piece_size == size) return result;
    high = lower_two_address(lowering, X86_SHL, 8,
                      x86_load_bytes(lowering, x86_at(memory, piece_size), size - piece_size),
                      mir_immediate((int64_t)piece_size * 8));
    return lower_two_address(lowering, X86_OR, 8, high, mir_reg(result));
}

void x86_store_bytes(Lowering *lowering, MirOperand memory, uint32_t reg, uint64_t size) {
    uint64_t piece_size = piece(size);
    lower_emit(lowering, X86_MOV, (int)piece_size, memory, mir_reg(reg));
    if (piece_size == size) return;
    reg = lower_two_address(lowering, X86_SHR, 8, reg, mir_immediate((int64_t)piece_size * 8));
    x86_store_bytes(lowering, x86_at(memory, piece_size), reg, size - piece_size);
}

void x86_copy_memory(Lowering *lowering, MirOperand destination, MirOperand source, uint64_t size) {
    uint64_t offset, piece_size;
    for (offset = 0; offset < size; offset += piece_size) {
        piece_size = piece(size - offset);
        x86_store_bytes(lowering, x86_at(destination, offset),
                        x86_load_bytes(lowering, x86_at(source, offset), piece_size), piece_size);
    }
}

#define INLINE_COPY 128 /* up to this many bytes are copied with instructions */

void x86_copy_block(Lowering *lowering, MirOperand destination, MirOperand source, uint64_t size) {
    if (size <= INLINE_COPY) {
        x86_copy_memory(lowering, destination, source, size);
    } else {
        uint32_t arguments[3];
        arguments[0] = x86_lea(lowering, destination);
        arguments[1] = x86_lea(lowering, source);
        arguments[2] = x86_number(lowering, size, 8);
        x86_call_libc(lowering, "memcpy", arguments);
    }
}

/* ---------------- stack ---------------- */

/* Windows commits the stack page by page, and each must be touched in order. */
void x86_stack_allocate(Lowering *lowering, uint32_t size) {
    uint32_t remaining, loop, step, done;
    if (!lowering->compiler->windows) {
        lower_emit(lowering, X86_SUB, 8, mir_reg(RSP), mir_reg(size));
        return;
    }
    remaining = lower_new_reg(lowering, MIR_INT);
    lower_copy(lowering, remaining, size);
    loop = lower_new_block(lowering);
    step = lower_new_block(lowering);
    done = lower_new_block(lowering);
    lower_jump(lowering, loop);
    lowering->block = loop;
    lower_emit(lowering, X86_CMP, 8, mir_reg(remaining), mir_immediate(X86_STACK_PAGE));
    lower_flag_branch(lowering, COND_B, done, step);
    lowering->block = step;
    lower_emit(lowering, X86_SUB, 8, mir_reg(RSP), mir_immediate(X86_STACK_PAGE));
    lower_emit(lowering, X86_TEST, 4, mir_memory(RSP, 0), mir_immediate(0));
    lower_emit(lowering, X86_SUB, 8, mir_reg(remaining), mir_immediate(X86_STACK_PAGE));
    lower_jump(lowering, loop);
    lowering->block = done;
    lower_emit(lowering, X86_SUB, 8, mir_reg(RSP), mir_reg(remaining));
    lower_emit(lowering, X86_TEST, 4, mir_memory(RSP, 0), mir_immediate(0));
}

static void allocate_dynamic(Lowering *lowering, uint32_t result, uint32_t size, uint64_t align) {
    size = lower_two_address(lowering, X86_ADD, 8, size,
                      mir_immediate(15 + (int64_t)(align > 16 ? align : 0)));
    lower_emit(lowering, X86_AND, 8, mir_reg(size), mir_immediate(-16));
    x86_stack_allocate(lowering, size);
    lower_emit(lowering, X86_COPY, 8, mir_reg(result), mir_reg(RSP));
    if (align > 16) {
        lower_emit(lowering, X86_ADD, 8, mir_reg(result), mir_immediate((int64_t)align - 1));
        lower_emit(lowering, X86_AND, 8, mir_reg(result), mir_immediate(-(int64_t)align));
    }
}

/* ---------------- integer arithmetic ---------------- */

static void lower_binary(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    int width = lower_width(lowering, instruction->type);
    uint32_t left = x86_value(lowering, instruction->first, instruction->type);
    set_result(
        lowering, instruction,
        lower_two_address(lowering, opcode, width, left,
                   second_operand(lowering, instruction->second, instruction->type, RAW, width)));
}

static void lower_shift(Lowering *lowering, const IrInstruction *instruction, int opcode,
                        int extension) {
    int width = lower_width(lowering, instruction->type);
    uint32_t shifted =
        operand_reg(lowering, instruction->first, instruction->type, extension, width);
    uint64_t amount;
    MirOperand count;
    if (integer_constant(lowering->compiler, instruction->second, &amount)) {
        count = mir_immediate((int64_t)(amount & (uint64_t)(width * 8 - 1)));
    } else {
        /* the processor looks at the low 5-6 bits: i1..i7 must have the rest cleared */
        uint32_t count_register =
            operand_reg(lowering, instruction->second, instruction->type,
                        lower_bits(lowering, instruction->type) < 8 ? ZERO : RAW, 4);
        lower_emit(lowering, X86_COPY, 8, mir_reg(RCX), mir_reg(count_register));
        count = mir_reg(RCX);
    }
    set_result(lowering, instruction, lower_two_address(lowering, opcode, width, shifted, count));
}

/* one-operand mul/div: rdx:rax on input and output. */
void x86_one_operand_math(Lowering *lowering, int opcode, int width, uint32_t operand,
                          uint32_t uses) {
    MirOperand none = {0};
    MirInstruction *instruction = lower_emit(lowering, opcode, width, mir_reg(operand), none);
    instruction->implicit_uses = uses;
    instruction->implicit_definitions = BIT(RAX) | BIT(RDX);
}

uint32_t x86_flag_value(Lowering *lowering, int condition) {
    MirOperand none = {0};
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, X86_SETCC, 1, mir_reg(result), none)->condition = (uint8_t)condition;
    return result;
}

static void lower_overflow(Lowering *lowering, const IrInstruction *instruction) {
    int opcode = instruction->opcode;
    bool multiply = opcode == IR_OP_SMULOF || opcode == IR_OP_UMULOF;
    bool sign = opcode == IR_OP_SADDOF || opcode == IR_OP_SSUBOF;
    uint32_t bits = lower_bits(lowering, instruction->type);
    int width = bits <= 32 ? 4 : 8;
    uint32_t padding = (uint32_t)(width * 8) - bits;
    if (multiply && padding) {
        lower_word_product(lowering, instruction);
        return;
    }
    uint32_t left = x86_value(lowering, instruction->first, instruction->type);
    uint32_t right = x86_value(lowering, instruction->second, instruction->type);
    if (opcode == IR_OP_UMULOF) {
        lower_copy(lowering, RAX, left);
        x86_one_operand_math(lowering, X86_MUL1, width, right, BIT(RAX));
    } else {
        /* Align the declared sign and carry positions with the hardware flags. */
        if (padding) {
            left = lower_two_address(lowering, X86_SHL, width, left, mir_immediate(padding));
            right = lower_two_address(lowering, X86_SHL, width, right, mir_immediate(padding));
        }
        bool add = opcode == IR_OP_SADDOF || opcode == IR_OP_UADDOF;
        lower_two_address(lowering, multiply ? X86_IMUL : add ? X86_ADD : X86_SUB, width, left, mir_reg(right));
    }
    set_result(lowering, instruction, x86_flag_value(lowering, sign || multiply ? COND_O : COND_B));
}

/* ---------------- comparisons ---------------- */

static int compare_flags(Lowering *lowering, const IrInstruction *instruction) {
    int opcode = instruction->opcode;
    IrType type = instruction->type;
    if (opcode <= IR_OP_UGE) {
        uint32_t bits = lower_bits(lowering, type);
        int extension = ir_signed_order(opcode) ? SIGN : ZERO;
        int width = lower_width(lowering, type);
        if (bits == 8 || bits == 16) {
            width = (int)bits / 8;
            extension = RAW;
        }
        uint32_t left = operand_reg(lowering, instruction->first, type, extension, width);
        MirOperand right = second_operand(lowering, instruction->second, type, extension, width);
        if (right.kind == MIR_IMMEDIATE && !right.immediate)
            lower_emit(lowering, X86_TEST, width, mir_reg(left), mir_reg(left));
        else
            lower_emit(lowering, X86_CMP, width, mir_reg(left), right);
    } else {
        lower_float_flags(lowering, instruction, X86_UCOMI);
    }
    return x86_condition(opcode);
}

static void lower_compare(Lowering *lowering, const IrInstruction *instruction) {
    int condition = compare_flags(lowering, instruction);
    uint32_t value = x86_flag_value(lowering, condition);
    if (!x86_single_condition(instruction->opcode)) {
        bool equal = instruction->opcode == IR_OP_FEQ;
        uint32_t parity = x86_flag_value(lowering, equal ? COND_NP : COND_P);
        value = lower_two_address(lowering, equal ? X86_AND : X86_OR, 4, value, mir_reg(parity));
    }
    set_result(lowering, instruction, value);
}

static void test_bool(Lowering *lowering, IrOperand operand) {
    lower_emit(lowering, X86_TEST, 1, mir_reg(x86_value(lowering, operand, IR_I1)), mir_immediate(1));
}

static void emit_float_binary(Lowering *lowering, const IrInstruction *instruction, int opcode,
                              uint32_t left, uint32_t right) {
    uint32_t result = lower_new_reg(lowering, MIR_FLOAT);
    lower_copy(lowering, result, left);
    lower_emit(lowering, opcode, instruction->type == IR_F32 ? 4 : 8, mir_reg(result), mir_reg(right));
    set_result(lowering, instruction, result);
}

static void lower_select(Lowering *lowering, const IrInstruction *instruction,
                         const IrInstruction *comparison) {
    bool is_float = ir_type_is_float(instruction->type);
    int width =
        is_float ? (instruction->type == IR_F32 ? 4 : 8) : lower_width(lowering, instruction->type);
    uint32_t if_true = x86_value(lowering, instruction->second, instruction->type),
             if_false = x86_value(lowering, instruction->third, instruction->type);
    /* MIN/MAX choose their second operand for equal values (including +/-0)
     * and unordered inputs. Only strict comparisons agree in both cases. */
    if (comparison && comparison->type == instruction->type &&
        (comparison->opcode == IR_OP_FLT || comparison->opcode == IR_OP_FGT)) {
        bool direct = comparison->first == instruction->second && comparison->second == instruction->third;
        bool reverse = comparison->first == instruction->third && comparison->second == instruction->second;
        if (direct || reverse) {
            bool minimum = (comparison->opcode == IR_OP_FLT) == direct;
            emit_float_binary(lowering, instruction, minimum ? X86_FMIN : X86_FMAX, if_true, if_false);
            return;
        }
    }
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    int condition = COND_NE;

    if (is_float) { /* cmov only exists for integer registers */
        uint32_t true_bits = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, X86_MOVD, width, mir_reg(true_bits), mir_reg(if_true));
        lower_emit(lowering, X86_MOVD, width, mir_reg(result), mir_reg(if_false));
        if_true = true_bits;
    } else {
        lower_copy(lowering, result, if_false);
    }
    if (comparison) condition = compare_flags(lowering, comparison);
    else test_bool(lowering, instruction->first);
    lower_emit(lowering, X86_CMOV, width, mir_reg(result), mir_reg(if_true))->condition = (uint8_t)condition;
    if (!instruction->result) return;
    if (is_float)
        lower_emit(lowering, X86_MOVD, width, mir_reg(lowering->local_registers[instruction->result]),
                 mir_reg(result));
    else
        lower_copy(lowering, lowering->local_registers[instruction->result], result);
}

/* ---------------- floating point and conversions ---------------- */

static void lower_float_binary(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    uint32_t left = x86_value(lowering, instruction->first, instruction->type),
             right = x86_value(lowering, instruction->second, instruction->type);
    emit_float_binary(lowering, instruction, opcode, left, right);
}

static void lower_negate(Lowering *lowering, const IrInstruction *instruction) {
    int width = instruction->type == IR_F32 ? 4 : 8;
    uint32_t bits = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, X86_MOVD, width, mir_reg(bits),
             mir_reg(x86_value(lowering, instruction->first, instruction->type)));
    lower_emit(lowering, X86_BTC, width, mir_reg(bits), mir_immediate(width * 8 - 1));
    if (instruction->result)
        lower_emit(lowering, X86_MOVD, width, mir_reg(lowering->local_registers[instruction->result]),
                 mir_reg(bits));
}

/* ---------------- bit counting and byte swapping ---------------- */

/* BSF and BSR leave the destination undefined on zero. Select the logical
 * width in that case. */
static uint32_t count_zeros(Lowering *lowering, uint32_t value, uint32_t bits, bool leading) {
    int width = bits <= 32 ? 4 : 8;
    uint32_t scan = lower_new_reg(lowering, MIR_INT);
    uint32_t result = x86_number(lowering, bits, width);
    lower_emit(lowering, leading ? X86_BSR : X86_BSF, width, mir_reg(scan), mir_reg(value));
    if (leading)
        scan = lower_two_address(lowering, X86_SUB, width, x86_number(lowering, bits - 1, width), mir_reg(scan));
    lower_emit(lowering, X86_TEST, width, mir_reg(value), mir_reg(value));
    lower_emit(lowering, X86_CMOV, width, mir_reg(result), mir_reg(scan))->condition = COND_NE;
    return result;
}

static uint32_t swap_bytes(Lowering *lowering, uint32_t value, uint32_t bits) {
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    MirOperand none = {0};

    lower_copy(lowering, result, value);
    lower_emit(lowering, X86_BSWAP, 8, mir_reg(result), none);
    if (bits != 64) /* the swap above reversed all 8 bytes: bring the real ones down to the bottom */
        result = lower_two_address(lowering, X86_SHR, 8, result, mir_immediate(64 - bits));
    return result;
}

uint32_t x86_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits) {
    switch (opcode) {
    case IR_OP_CLZ: case IR_OP_CTZ: return count_zeros(lowering, value, bits, opcode == IR_OP_CLZ);
    case IR_OP_POPCOUNT: return lower_popcount(lowering, value, bits <= 32 ? 4 : 8);
    default: return swap_bytes(lowering, value, bits);
    }
}

static void lower_bit_operation(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = lower_bits(lowering, instruction->type);
    int width = instruction->opcode == IR_OP_BSWAP ? 8 : lower_width(lowering, instruction->type);
    uint32_t value = operand_reg(lowering, instruction->first, instruction->type, ZERO, width);
    set_result(lowering, instruction, x86_bit_operation_value(lowering, instruction->opcode, value, bits));
}

/* u64 -> float: the processor would take the top bit for a sign. */
static void u64_to_float(Lowering *lowering, uint32_t destination, uint32_t value, int opcode,
                         int size) {
    uint32_t small_block = lower_new_block(lowering), large_block = lower_new_block(lowering),
             done_block = lower_new_block(lowering);
    uint32_t half, low_bit;

    lower_emit(lowering, X86_TEST, 8, mir_reg(value), mir_reg(value));
    lower_flag_branch(lowering, COND_S, large_block, small_block);
    lowering->block = small_block;
    lower_emit(lowering, opcode, 8, mir_reg(destination), mir_reg(value));
    lower_jump(lowering, done_block);
    lowering->block = large_block; /* halve keeping the lowest bit for rounding, then double */
    half = lower_two_address(lowering, X86_SHR, 8, value, mir_immediate(1));
    low_bit = lower_two_address(lowering, X86_AND, 8, value, mir_immediate(1));
    lower_emit(lowering, X86_OR, 8, mir_reg(half), mir_reg(low_bit));
    lower_emit(lowering, opcode, 8, mir_reg(destination), mir_reg(half));
    lower_emit(lowering, X86_FADD, size, mir_reg(destination), mir_reg(destination));
    lower_jump(lowering, done_block);
    lowering->block = done_block;
}

/* float -> u64: values from 2^63 up do not fit the signed conversion. */
static void float_to_u64(Lowering *lowering, uint32_t destination, uint32_t value, IrType from) {
    int size = from == IR_F32 ? 4 : 8, opcode = from == IR_F32 ? X86_CVTTSS2SI : X86_CVTTSD2SI;
    uint32_t small_block = lower_new_block(lowering), large_block = lower_new_block(lowering),
             done_block = lower_new_block(lowering);
    uint32_t limit = float_constant(lowering, 9223372036854775808.0, size);
    uint32_t excess = lower_new_reg(lowering, MIR_FLOAT);

    lower_emit(lowering, X86_UCOMI, size, mir_reg(value), mir_reg(limit));
    lower_flag_branch(lowering, COND_AE, large_block, small_block);
    lowering->block = small_block;
    lower_emit(lowering, opcode, 8, mir_reg(destination), mir_reg(value));
    lower_jump(lowering, done_block);
    lowering->block = large_block;
    lower_copy(lowering, excess, value);
    lower_emit(lowering, X86_FSUB, size, mir_reg(excess), mir_reg(limit));
    lower_emit(lowering, opcode, 8, mir_reg(destination), mir_reg(excess));
    lower_emit(lowering, X86_BTC, 8, mir_reg(destination), mir_immediate(63));
    lower_jump(lowering, done_block);
    lowering->block = done_block;
}

static void lower_convert(Lowering *lowering, const IrInstruction *instruction) {
    IrType from = instruction->type, to = instruction->extra;
    uint32_t result, operand_register, bits;

    switch (instruction->opcode) {
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
        result = x86_extended(lowering, instruction->first, from, instruction->opcode == IR_OP_SEXT,
                              lower_width(lowering, to));
        break;
    case IR_OP_INTTOPTR: result = x86_extended(lowering, instruction->first, from, false, 8); break;
    case IR_OP_TRUNC:
    case IR_OP_PTRTOINT: result = x86_value(lowering, instruction->first, from); break;
    case IR_OP_BITCAST:
        result = lower_new_reg(lowering, lower_class(to));
        operand_register = x86_value(lowering, instruction->first, from);
        lower_emit(lowering, X86_MOVD, from == IR_F32 || to == IR_F32 ? 4 : 8, mir_reg(result),
                 mir_reg(operand_register));
        break;
    case IR_OP_FPEXT:
    case IR_OP_FPTRUNC:
        result = lower_new_reg(lowering, MIR_FLOAT);
        operand_register = x86_value(lowering, instruction->first, from);
        lower_emit(lowering, instruction->opcode == IR_OP_FPEXT ? X86_CVTSS2SD : X86_CVTSD2SS, 8,
                 mir_reg(result), mir_reg(operand_register));
        break;
    case IR_OP_SITOFP:
    case IR_OP_UITOFP: {
        bool sign = instruction->opcode == IR_OP_SITOFP;
        result = lower_new_reg(lowering, MIR_FLOAT);
        int opcode = to == IR_F32 ? X86_CVTSI2SS : X86_CVTSI2SD, width;
        bits = lower_bits(lowering, from);
        width = bits < 32 || (bits == 32 && sign) ? 4 : 8;
        operand_register = x86_extended(lowering, instruction->first, from, sign, width);
        if (!sign && bits == 64)
            u64_to_float(lowering, result, operand_register, opcode, to == IR_F32 ? 4 : 8);
        else
            lower_emit(lowering, opcode, width, mir_reg(result), mir_reg(operand_register));
        break;
    }
    default: /* fptosi, fptoui */
        result = lower_new_reg(lowering, MIR_INT);
        operand_register = x86_value(lowering, instruction->first, from);
        bits = lower_bits(lowering, to);
        if (instruction->opcode == IR_OP_FPTOUI && bits == 64) {
            float_to_u64(lowering, result, operand_register, from);
        } else { /* unsigned integers below 64 bits fit the signed 64-bit conversion */
            int width = bits < 32 || (bits == 32 && instruction->opcode == IR_OP_FPTOSI) ? 4 : 8;
            lower_emit(lowering, from == IR_F32 ? X86_CVTTSS2SI : X86_CVTTSD2SI, width,
                     mir_reg(result), mir_reg(operand_register));
        }
        break;
    }
    set_result(lowering, instruction, result);
}

/* ---------------- memory access and addresses ---------------- */

static void lower_load(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_address(lowering, instruction->first);
    uint32_t result_register = instruction->result
                                   ? lowering->local_registers[instruction->result]
                                   : lower_new_reg(lowering, lower_class(instruction->type));
    if (ir_type_is_float(instruction->type))
        lower_emit(lowering, X86_FMOV, instruction->type == IR_F32 ? 4 : 8, mir_reg(result_register),
                 memory);
    else
        lower_copy(
            lowering, result_register,
            x86_load_bytes(lowering, memory, lowering->compiler->layouts[instruction->type].size));
}

static void lower_store(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_address(lowering, instruction->second);
    uint64_t size = lowering->compiler->layouts[instruction->type].size, value;
    uint32_t bits = lower_bits(lowering, instruction->type);

    if (ir_type_is_float(instruction->type)) {
        lower_emit(lowering, X86_FMOV, (int)size, memory,
                 mir_reg(x86_value(lowering, instruction->first, instruction->type)));
    } else if (integer_constant(lowering->compiler, instruction->first, &value)) {
        value = ir_truncate(value, bits);
        lower_emit(lowering, X86_MOV, (int)size, memory, integer_operand(lowering, value, (int)size));
    } else {
        uint32_t value_register = x86_value(lowering, instruction->first, instruction->type);
        if (bits != size * 8)
            value_register =
                x86_extend_reg(lowering, value_register, bits, false, size < 8 ? 4 : 8);
        x86_store_bytes(lowering, memory, value_register, size);
    }
}

/* ---------------- atomics ---------------- */

/* Aligned x86 loads acquire and stores release. A load can bypass an earlier
 * store to a different address, so a sequentially consistent store ends with a
 * full fence. Locked read-modify-write instructions already order both sides. */

static void lower_atomic_load(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = x86_value(lowering, instruction->first, IR_PTR);
    set_result(lowering, instruction,
              x86_load_bytes(lowering, mir_memory(address, 0),
                             lower_bits(lowering, instruction->type) / 8));
}

static void lower_atomic_store(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t address = x86_value(lowering, instruction->second, IR_PTR);
    uint32_t value = x86_value(lowering, instruction->first, instruction->type);
    x86_store_bytes(lowering, mir_memory(address, 0), value, lower_bits(lowering, instruction->type) / 8);
    if (instruction->mode == IR_ORDER_SEQCST) lower_emit0(lowering, X86_MFENCE, 0);
}

static void lower_fence(Lowering *lowering, const IrInstruction *instruction) {
    if (instruction->mode == IR_ORDER_SEQCST) lower_emit0(lowering, X86_MFENCE, 0);
    /* acquire/release/acq_rel need nothing on x86: see the note above lower_atomic_load. */
}

/* add and sub have a direct native instruction (xadd, negating the operand first for
 * sub, since there is no xsub); it is already a full barrier regardless of the
 * requested order, like every locked instruction on x86, so every order maps to the
 * same code. */
static void lower_atomic_add_sub(Lowering *lowering, const IrInstruction *instruction) {
    int width = lower_width(lowering, instruction->type);
    int size = (int)(lower_bits(lowering, instruction->type) / 8); /* the real, maybe narrower, memory size */
    uint32_t address = x86_value(lowering, instruction->first, IR_PTR);
    uint32_t value = x86_value(lowering, instruction->second, instruction->type);
    /* always a fresh register: xadd overwrites its register operand with the old
     * memory value, and must not clobber a register the source ir value still owns. */
    uint32_t delta;
    if (instruction->opcode == IR_OP_ATOMIC_SUB)
        delta = lower_two_address(lowering, X86_SUB, width, x86_number(lowering, 0, width), mir_reg(value));
    else {
        delta = lower_new_reg(lowering, MIR_INT);
        lower_copy(lowering, delta, value);
    }
    /* xadd, like every lock-prefixed instruction, only ever touches the `size` bytes
     * its operand size selects, in memory and in the register alike, so computing
     * `delta` at the wider `width` above and emitting the instruction at the real
     * `size` here is safe: the untouched high bits of the register are simply along
     * for the ride, same as everywhere else in this backend. */
    lower_emit(lowering, X86_XADD, size, mir_memory(address, 0), mir_reg(delta));
    set_result(lowering, instruction, delta); /* xadd leaves the old value right here */
}

static void lower_atomic_xchg(Lowering *lowering, const IrInstruction *instruction) {
    int size = (int)(lower_bits(lowering, instruction->type) / 8);
    uint32_t address = x86_value(lowering, instruction->first, IR_PTR);
    /* a fresh register, so xchg (which overwrites its register operand with the old
     * memory value) doesn't clobber whatever other use the source ir value still has. */
    uint32_t value = lower_new_reg(lowering, MIR_INT);
    lower_copy(lowering, value, x86_value(lowering, instruction->second, instruction->type));
    lower_emit(lowering, X86_XCHG, size, mir_memory(address, 0), mir_reg(value));
    set_result(lowering, instruction, value);
}

/* no native fetch-and-apply instruction exists for and/or/xor, so this is the
 * standard compare-and-swap retry loop: read the current value, compute what it
 * should become, and try to install that, starting over on any lost race. rax is
 * never live across the back edge: it is loaded from (and, on a lost race, holds) the
 * ordinary virtual register `old` right where cmpxchg needs it, then handed straight
 * back, the same discipline lower_divide uses for rax/rdx, just repeated once more. */
static void lower_atomic_bitop(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    int width = lower_width(lowering, instruction->type);
    int size = (int)(lower_bits(lowering, instruction->type) / 8);
    uint32_t address = x86_value(lowering, instruction->first, IR_PTR);
    uint32_t value = x86_value(lowering, instruction->second, instruction->type);
    uint32_t retry_block = lower_new_block(lowering), done_block = lower_new_block(lowering);
    uint32_t old, attempt;
    MirInstruction *cmpxchg;

    /* the exact size, zero-extended, same as an ordinary atomic load: a narrow atomic
     * object must never be read as if it were wider than it is. */
    old = x86_load_bytes(lowering, mir_memory(address, 0), size);
    lower_jump(lowering, (int64_t)retry_block);

    lowering->block = retry_block;
    attempt = lower_two_address(lowering, opcode, width, old, mir_reg(value));
    lower_copy(lowering, RAX, old);
    cmpxchg = lower_emit(lowering, X86_CMPXCHG, size, mir_memory(address, 0), mir_reg(attempt));
    cmpxchg->implicit_uses = cmpxchg->implicit_definitions = BIT(RAX);
    lower_copy(lowering, old, RAX);
    lower_flag_branch(lowering, COND_NE, (int64_t)retry_block, (int64_t)done_block);

    lowering->block = done_block;
    set_result(lowering, instruction, old);
}

static void lower_cmpxchg(Lowering *lowering, const IrInstruction *instruction) {
    int size = (int)(lower_bits(lowering, instruction->type) / 8);
    uint32_t address = x86_value(lowering, instruction->first, IR_PTR);
    uint32_t expected = x86_value(lowering, instruction->second, instruction->type);
    uint32_t new_value = x86_value(lowering, instruction->third, instruction->type);
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    MirInstruction *cmpxchg;

    lower_copy(lowering, RAX, expected);
    cmpxchg = lower_emit(lowering, X86_CMPXCHG, size, mir_memory(address, 0), mir_reg(new_value));
    cmpxchg->implicit_uses = cmpxchg->implicit_definitions = BIT(RAX);
    lower_copy(lowering, result, RAX); /* old value, success or not, same discipline as lower_divide */
    set_result(lowering, instruction, result);
}

static void lower_memory_block(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t arguments[3];
    uint64_t length;
    if (instruction->opcode == IR_OP_MEMCPY &&
        integer_constant(lowering->compiler, instruction->third, &length) && length <= 64) {
        MirOperand destination = x86_address(lowering, instruction->first);
        MirOperand source = x86_address(lowering, instruction->second);
        x86_copy_memory(lowering, destination, source, length);
        return;
    }
    lower_memory_arguments(lowering, instruction, arguments);
    x86_call_libc(lowering, ir_opcodes[instruction->opcode].name, arguments);
}

static MirOperand element_pointer_memory(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t element_size = instruction->opcode == IR_OP_PTRADD
                                ? 1
                                : lowering->compiler->layouts[instruction->type].size,
             offset_value;
    MirOperand memory = mir_memory(x86_value(lowering, instruction->first, IR_PTR), 0);

    if (integer_constant(lowering->compiler, instruction->second, &offset_value) &&
        fits_signed_field(offset_value * element_size, 32)) {
        memory.immediate = (int64_t)(offset_value * element_size);
    } else {
        memory.index = x86_value(lowering, instruction->second, IR_ISIZE);
        if (element_size == 1 || element_size == 2 || element_size == 4 || element_size == 8)
            memory.scale = (uint8_t)element_size;
        else
            memory.index = lower_two_address(lowering, X86_IMUL, 8, memory.index,
                                      mir_reg(x86_number(lowering, element_size, 8)));
    }
    return memory;
}

static void lower_element_pointer(Lowering *lowering, const IrInstruction *instruction) {
    set_result(lowering, instruction, x86_lea(lowering, element_pointer_memory(lowering, instruction)));
}

static MirOperand field_pointer_memory(Lowering *lowering, const IrInstruction *instruction) {
    return x86_at(x86_address(lowering, instruction->first),
                  field_offset(lowering->compiler, instruction->type, instruction->extra));
}

static void lower_tls_address(Lowering *lowering, const IrInstruction *instruction) {
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    uint32_t reg = lower_new_reg(lowering, MIR_INT);
    MirOperand none = {0};

    if (lowering->compiler->macos) {
        const char *name = asm_symbol_name(lowering->compiler, symbol->name);
        /* The first word of the TLV descriptor points to dyld's resolver. */
        lower_emit(lowering, X86_MOV, 8, mir_reg(RDI), symbol_memory(name, MIR_TLVP));
        x86_emit_call(lowering, mir_memory(RDI, 0), BIT64(RDI), &x86_sysv);
        lower_copy(lowering, reg, RAX);
    } else if (lowering->compiler->target == IR_TARGET_X86_64_OPENBSD) {
        MirOperand helper = {.kind = MIR_SYMBOL, .symbol = "__emutls_get_address", .relocation = MIR_PLT};
        IrSymbol descriptor = *symbol;
        descriptor.name = openbsd_emutls_name(lowering->compiler, symbol, false);
        if (descriptor.flags & IR_SYMBOL_EXPORT) descriptor.flags |= IR_SYMBOL_EXTERN;
        lower_copy(lowering, RDI, symbol_address(lowering, &descriptor));
        x86_emit_call(lowering, helper, BIT64(RDI), &x86_sysv);
        lower_copy(lowering, reg, RAX);
    } else if (lowering->compiler->windows) { /* TEB -> TLS block array -> module block -> offset */
        uint32_t index = lower_new_reg(lowering, MIR_INT);
        MirOperand entry;
        lower_emit(lowering, X86_MOV, 4, mir_reg(index), symbol_memory("_tls_index", MIR_DIRECT));
        lower_emit(lowering, X86_TEB, 8, mir_reg(reg), none);
        entry = mir_memory(reg, 0);
        entry.index = index;
        entry.scale = 8;
        lower_emit(lowering, X86_MOV, 8, mir_reg(reg), entry);
        entry = mir_memory(reg, 0);
        entry.symbol = symbol->name;
        entry.relocation = MIR_SECREL;
        lower_emit(lowering, X86_LEA, 8, mir_reg(reg), entry);
    } else if (lowering->compiler->tls_model == ELF_TLS_GENERAL_DYNAMIC) {
        MirOperand descriptor = {.kind = MIR_SYMBOL, .symbol = symbol->name, .relocation = MIR_TLSGD};
        x86_emit_call(lowering, descriptor, 0, &x86_sysv);
        lower_copy(lowering, reg, RAX);
    } else {
        lower_emit(lowering, X86_TLSBASE, 8, mir_reg(reg), none);
        if (lowering->compiler->tls_model == ELF_TLS_INITIAL_EXEC || (symbol->flags & IR_SYMBOL_EXTERN)) {
            lower_emit(lowering, X86_ADD, 8, mir_reg(reg), symbol_memory(symbol->name, MIR_GOTTPOFF));
        } else {
            MirOperand memory = mir_memory(reg, 0);
            memory.symbol = symbol->name;
            memory.relocation = MIR_TPOFF;
            lower_emit(lowering, X86_LEA, 8, mir_reg(reg), memory);
        }
    }
    set_result(lowering, instruction, reg);
}

/* ---------------- branches ---------------- */

static void branch_case(Lowering *lowering, uint32_t value, uint32_t bits,
                        uint64_t low, uint64_t span, int64_t target) {
    int width = bits <= 32 ? 4 : 8;
    if (bits == 1 && !span && low) {
        lower_emit(lowering, X86_TEST, 1, mir_reg(value), mir_immediate(1));
        lower_branch_out(lowering, COND_NE, target);
        return;
    }
    if (span && low) {
        /* Preserve the selector for later cases without a separate copy. */
        uint64_t delta = 0 - low;
        if (width == 4 || fits_signed_field(delta, 32))
            value = x86_lea(lowering, mir_memory(value, (int32_t)delta));
        else
            value = lower_two_address(lowering, X86_SUB, width, value, integer_operand(lowering, low, width));
        value = x86_extend_reg(lowering, value, bits, false, width);
    }
    lower_emit(lowering, X86_CMP, width, mir_reg(value), integer_operand(lowering, span ? span : low, width));
    lower_branch_out(lowering, span ? COND_BE : COND_E, target);
}

/* ---------------- instruction dispatch ---------------- */

static void lower_instruction(Lowering *lowering, const IrInstruction *instruction, bool in_entry) {
    if (lowering->compiler->wide_integer && lower_wide(lowering, instruction)) return;
    if (ir_is_comparison(instruction->opcode)) lower_compare(lowering, instruction);
    else if (ir_is_cast(instruction->opcode)) lower_convert(lowering, instruction);
    else switch (instruction->opcode) {
    case IR_OP_ADD: lower_binary(lowering, instruction, X86_ADD); break;
    case IR_OP_SUB: lower_binary(lowering, instruction, X86_SUB); break;
    case IR_OP_MUL: lower_binary(lowering, instruction, X86_IMUL); break;
    case IR_OP_AND: lower_binary(lowering, instruction, X86_AND); break;
    case IR_OP_OR: lower_binary(lowering, instruction, X86_OR); break;
    case IR_OP_XOR: lower_binary(lowering, instruction, X86_XOR); break;
    case IR_OP_SHL: lower_shift(lowering, instruction, X86_SHL, RAW); break;
    case IR_OP_LSHR: lower_shift(lowering, instruction, X86_SHR, ZERO); break;
    case IR_OP_ASHR: lower_shift(lowering, instruction, X86_SAR, SIGN); break;
    case IR_OP_SMULH:
    case IR_OP_UMULH: lower_word_product(lowering, instruction); break;
    case IR_OP_SADDOF:
    case IR_OP_UADDOF:
    case IR_OP_SSUBOF:
    case IR_OP_USUBOF:
    case IR_OP_SMULOF:
    case IR_OP_UMULOF: lower_overflow(lowering, instruction); break;
    case IR_OP_FADD: lower_float_binary(lowering, instruction, X86_FADD); break;
    case IR_OP_FSUB: lower_float_binary(lowering, instruction, X86_FSUB); break;
    case IR_OP_FMUL: lower_float_binary(lowering, instruction, X86_FMUL); break;
    case IR_OP_FDIV: lower_float_binary(lowering, instruction, X86_FDIV); break;
    case IR_OP_FNEG: lower_negate(lowering, instruction); break;
    case IR_OP_CTZ: case IR_OP_CLZ: case IR_OP_POPCOUNT: case IR_OP_BSWAP:
        lower_bit_operation(lowering, instruction);
        break;
    case IR_OP_ATOMIC_LOAD: lower_atomic_load(lowering, instruction); break;
    case IR_OP_ATOMIC_STORE: lower_atomic_store(lowering, instruction); break;
    case IR_OP_ATOMIC_ADD:
    case IR_OP_ATOMIC_SUB: lower_atomic_add_sub(lowering, instruction); break;
    case IR_OP_ATOMIC_XCHG: lower_atomic_xchg(lowering, instruction); break;
    case IR_OP_ATOMIC_AND: lower_atomic_bitop(lowering, instruction, X86_AND); break;
    case IR_OP_ATOMIC_OR: lower_atomic_bitop(lowering, instruction, X86_OR); break;
    case IR_OP_ATOMIC_XOR: lower_atomic_bitop(lowering, instruction, X86_XOR); break;
    case IR_OP_CMPXCHG: lower_cmpxchg(lowering, instruction); break;
    case IR_OP_FENCE: lower_fence(lowering, instruction); break;
    case IR_OP_COPY:
        set_result(lowering, instruction,
                   x86_value(lowering, instruction->first, instruction->type));
        break;
    case IR_OP_SELECT: lower_select(lowering, instruction, NULL); break;
    case IR_OP_ALLOCA: {
        int64_t slot = lower_alloca(lowering, instruction, in_entry, allocate_dynamic);
        if (slot && lowering->x86.definition_counts[instruction->result] == 1)
            x86_save_address(lowering, instruction->result, mir_memory(MIR_FRAME, slot));
        break;
    }
    case IR_OP_LOAD: lower_load(lowering, instruction); break;
    case IR_OP_STORE: lower_store(lowering, instruction); break;
    case IR_OP_MEMCPY:
    case IR_OP_MEMMOVE:
    case IR_OP_MEMSET: lower_memory_block(lowering, instruction); break;
    case IR_OP_FIELDPTR:
        set_result(lowering, instruction, x86_lea(lowering, field_pointer_memory(lowering, instruction)));
        break;
    case IR_OP_ELEMPTR:
    case IR_OP_PTRADD: lower_element_pointer(lowering, instruction); break;
    case IR_OP_TLSADDR: lower_tls_address(lowering, instruction); break;
    case IR_OP_CALL: x86_call(lowering, instruction); break;
    case IR_OP_VASTART: x86_vastart(lowering, instruction); break;
    case IR_OP_VAARG: x86_vaarg(lowering, instruction); break;
    case IR_OP_ASM: x86_asm(lowering, instruction); break;
    case IR_OP_BR:
        test_bool(lowering, instruction->first);
        lower_flag_branch(lowering, COND_NE, mir_pending_block(instruction->second),
                          mir_pending_block(instruction->third));
        break;
    case IR_OP_SWITCH: lower_switch(lowering, instruction, 32, branch_case); break;
    case IR_OP_RET: x86_return(lowering, instruction); break;
    case IR_OP_TRAP:
    case IR_OP_UNREACHABLE: lower_emit0(lowering, X86_UD2, 8); break;
    default:
        compile_error(lowering->compiler, lowering->line, "'%s' is not supported yet",
                      instruction->opcode < IR_OP_COUNT ? ir_opcodes[instruction->opcode].name : "unknown opcode");
        break;
    }
}

static bool uses_comparison_flags(const Lowering *lowering, const IrInstruction *instruction) {
    return lower_scalar_comparison(lowering, instruction) && x86_single_condition(instruction->opcode) &&
           lowering->use_counts[instruction->result] == 1;
}

/* A folded address is evaluated at the memory access. Its destination,
 * base and index must all keep their original values until then. */
static bool fuses_address(const Lowering *lowering, const IrInstruction *instruction, uint32_t block) {
    int opcode = instruction->opcode;
    if (opcode != IR_OP_FIELDPTR && opcode != IR_OP_ELEMPTR && opcode != IR_OP_PTRADD) return false;
    IrOperand result = instruction->result, base = instruction->first, index = instruction->second;
    const uint32_t *definitions = lowering->x86.definition_counts;
    return result && definitions[result] == 1 && lowering->x86.address_blocks[result] == block + 1 &&
           (ir_is_constant(base) || definitions[base] == 1) &&
           (opcode == IR_OP_FIELDPTR || ir_is_constant(index) || definitions[index] == 1);
}

static uint32_t combine_instructions(Lowering *lowering, uint32_t block_index,
                                     const IrInstruction *instruction, uint32_t remaining) {
    if (uses_comparison_flags(lowering, instruction)) {
        if (lower_comparison_branch(lowering, block_index, instruction, remaining, compare_flags))
            return remaining;
        const IrInstruction *next = instruction + 1;
        bool intervening = remaining > 2 && lower_can_delay_comparison(instruction, next);
        const IrInstruction *select = intervening ? next + 1 : next;
        if (lower_selects(lowering, select, instruction->result)) {
            if (intervening) lower_instruction(lowering, next, false);
            lower_select(lowering, select, instruction);
            return intervening ? 3 : 2;
        }
    }
    if (fuses_address(lowering, instruction, block_index)) {
        MirOperand address = instruction->opcode == IR_OP_FIELDPTR ? field_pointer_memory(lowering, instruction)
                                                                   : element_pointer_memory(lowering, instruction);
        x86_save_address(lowering, instruction->result, address);
        return 1;
    }
    return 0;
}

/* ---------------- function ---------------- */

void x86_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine) {
    Lowering lowering;
    lower_init(&lowering, compiler, symbol, machine, &x86_ops);
    lower_count_locals(&lowering, COUNT_USES | COUNT_DEFINITIONS | TRACK_ADDRESSES);
    x86_entry(&lowering);
    lower_blocks(&lowering, NULL, lower_instruction, combine_instructions);
}
