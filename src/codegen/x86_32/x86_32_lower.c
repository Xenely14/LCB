/* Translates an IR function into x86-32 instructions over virtual registers. */
#include "x86_32_lower.h"

/* ---------------- instructions and registers ---------------- */

MirInstruction *x86_32_emit(Lowering *lowering, int opcode, MirOperand destination,
                           MirOperand source) {
    if (opcode == X86_32_CALL || opcode == X86_32_TLS_GD) lowering->machine->needs_call_alignment = true;
    return mir_emit(lowering->machine, lowering->block, opcode, 4, destination, source);
}

MirInstruction *x86_32_emit0(Lowering *lowering, int opcode) {
    MirOperand none = {0};
    return x86_32_emit(lowering, opcode, none, none);
}

uint32_t x86_32_new_reg(Lowering *lowering) { return mir_new_reg(lowering->machine, MIR_INT); }

void x86_32_copy(Lowering *lowering, uint32_t destination, uint32_t source) {
    x86_32_emit(lowering, X86_32_COPY, mir_reg(destination), mir_reg(source));
}

uint32_t x86_32_bits(Lowering *lowering, IrType type) {
    const IrTypeInfo *type_info = &lowering->compiler->module->types.data[type];
    if (type_info->kind != IR_KIND_INT) return 32; /* ptr/isize: both 4 bytes on this target */
    if (type_info->bits <= 32) return type_info->bits;
    compile_error(lowering->compiler, lowering->line,
                  "integers wider than 32 bits are not supported yet on x86-32");
    return 32;
}

uint32_t x86_32_number(Lowering *lowering, uint32_t value) {
    uint32_t reg = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(reg), mir_immediate((int32_t)value));
    return reg;
}

/* ---------------- symbol addresses ---------------- */

static uint32_t got_pointer(Lowering *lowering) {
    if (lowering->x86.got_pointer) return lowering->x86.got_pointer;
    Compiler *compiler = lowering->compiler;
    if (!compiler->x86_32_got_thunk)
        compiler->x86_32_got_thunk = arena_concat(&compiler->arena, compiler->local_prefix, "x86_32_get_pc_ax");
    /* Append to the prologue after the incoming environment in EAX has been saved. */
    uint32_t block = lowering->block;
    lowering->block = 0;
    MirOperand thunk = {.kind = MIR_SYMBOL, .symbol = compiler->x86_32_got_thunk};
    x86_32_emit(lowering, X86_32_GOT_BASE, thunk, (MirOperand){0})->implicit_definitions = BIT(EAX);
    lowering->x86.got_pointer = x86_32_new_reg(lowering);
    x86_32_copy(lowering, lowering->x86.got_pointer, EAX);
    lowering->block = block;
    return lowering->x86.got_pointer;
}

static MirOperand got_memory(Lowering *lowering, const char *symbol, uint8_t relocation) {
    MirOperand operand = mir_memory(got_pointer(lowering), 0);
    operand.symbol = symbol;
    operand.relocation = relocation;
    return operand;
}

MirOperand x86_32_local_address(Lowering *lowering, const char *name) {
    if (lowering->compiler->windows) {
        MirOperand address = mir_memory(MIR_NO_REG, 0);
        address.symbol = name;
        return address;
    }
    return got_memory(lowering, name, MIR_GOTOFF);
}

MirOperand x86_32_external_target(Lowering *lowering, const char *name) {
    if (lowering->compiler->windows) {
        MirOperand target = {.kind = MIR_SYMBOL, .symbol = asm_symbol_name(lowering->compiler, name)};
        return target;
    }
    /* A GOT-indirect call can use any base register. The i386 PLT needs EBX. */
    return got_memory(lowering, name, MIR_GOT);
}

static bool uses_indirection(const Lowering *lowering, const IrSymbol *symbol) {
    if (lowering->compiler->windows) return (symbol->flags & IR_SYMBOL_IMPORT) != 0;
    return (symbol->flags & (IR_SYMBOL_EXTERN | IR_SYMBOL_EXPORT | IR_SYMBOL_DLLEXPORT)) != 0;
}

static uint32_t address_of_label(Lowering *lowering, const char *label) {
    return x86_32_lea(lowering, x86_32_local_address(lowering, label));
}

static uint32_t symbol_address(Lowering *lowering, const IrSymbol *symbol) {
    const char *name = asm_symbol_name(lowering->compiler, symbol->name);
    uint32_t reg;
    MirOperand slot;
    if (!uses_indirection(lowering, symbol)) return address_of_label(lowering, name);
    if (lowering->compiler->windows)
        slot = x86_32_local_address(lowering, asm_import_name(lowering->compiler, name));
    else
        slot = x86_32_external_target(lowering, name);
    reg = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(reg), slot);
    return reg;
}

MirOperand x86_32_symbol_target(Lowering *lowering, const IrSymbol *symbol) {
    MirOperand operand = {0};
    const char *name = asm_symbol_name(lowering->compiler, symbol->name);
    if (uses_indirection(lowering, symbol))
        return lowering->compiler->windows ? x86_32_local_address(lowering, asm_import_name(lowering->compiler, name))
                                           : x86_32_external_target(lowering, name);
    operand.kind = MIR_SYMBOL;
    operand.symbol = name;
    operand.relocation = MIR_DIRECT;
    return operand;
}

/* ---------------- values ---------------- */

uint32_t x86_32_value(Lowering *lowering, IrOperand operand, IrType type) {
    const IrConstant *constant;
    uint64_t value;
    (void)type; /* every value here is already 32 bits or narrower */
    if (!ir_is_constant(operand)) return lowering->local_registers[operand];
    if (integer_constant(lowering->compiler, operand, &value)) return x86_32_number(lowering, (uint32_t)value);
    constant = ir_constant(lowering->compiler->module, operand);
    switch (constant->kind) {
    case IR_CONSTANT_SYMBOL:
        return symbol_address(lowering, ir_symbol_operand(lowering->compiler->module, operand));
    case IR_CONSTANT_FLOAT:
        compile_error(lowering->compiler, lowering->line, "expected an integer or address in an x86-32 register");
        return x86_32_number(lowering, 0);
    default:
        return address_of_label(lowering, pool_string(lowering->compiler, constant));
    }
}

uint32_t x86_32_double_shift(Lowering *lowering, bool left, uint32_t word, uint32_t adjacent,
                             MirOperand count) {
    uint32_t result = x86_32_new_reg(lowering);
    x86_32_copy(lowering, result, word);
    if (adjacent != EDX) x86_32_copy(lowering, EDX, adjacent);
    x86_32_emit(lowering, left ? X86_32_SHLD : X86_32_SHRD, mir_reg(result), count)->implicit_uses = BIT(EDX);
    return result;
}

uint32_t x86_32_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed) {
    uint32_t result;
    int shift = 32 - (int)bits;
    if (shift <= 0) return source;
    result = x86_32_new_reg(lowering);
    if (bits == 8) {
        x86_32_emit(lowering, is_signed ? X86_32_MOVSX8 : X86_32_MOVZX8, mir_reg(result),
                   mir_reg(source));
    } else if (bits == 16) {
        x86_32_emit(lowering, is_signed ? X86_32_MOVSX16 : X86_32_MOVZX16, mir_reg(result),
                   mir_reg(source));
    } else if (!is_signed) {
        return x86_32_binary(lowering, X86_32_AND, source, mir_immediate(((int64_t)1 << bits) - 1));
    } else {
        result = x86_32_binary(lowering, X86_32_SHL, source, mir_immediate(shift));
        x86_32_emit(lowering, X86_32_SAR, mir_reg(result), mir_immediate(shift));
    }
    return result;
}

uint32_t x86_32_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed) {
    uint32_t bits = x86_32_bits(lowering, type);
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value))
        return x86_32_number(lowering, (uint32_t)ir_extend(value, bits, is_signed));
    return x86_32_extend_reg(lowering, x86_32_value(lowering, operand, type), bits, is_signed);
}

enum { RAW, ZERO, SIGN }; /* how to prepare the upper bits of an operand */

static uint32_t operand_reg(Lowering *lowering, IrOperand operand, IrType type, int extension) {
    return extension == RAW ? x86_32_value(lowering, operand, type)
                            : x86_32_extended(lowering, operand, type, extension == SIGN);
}

/* Second operand: an immediate if it fits into the instruction. */
static MirOperand second_operand(Lowering *lowering, IrOperand operand, IrType type, int extension) {
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value)) {
        if (extension != RAW) value = ir_extend(value, x86_32_bits(lowering, type), extension == SIGN);
        return mir_immediate((int32_t)(uint32_t)value);
    }
    return mir_reg(operand_reg(lowering, operand, type, extension));
}

/* ---------------- memory ---------------- */

MirOperand x86_32_at(MirOperand memory, int64_t offset) {
    memory.immediate += offset;
    return memory;
}

MirOperand x86_32_address(Lowering *lowering, IrOperand pointer) {
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, pointer);
    if (symbol && !uses_indirection(lowering, symbol))
        return x86_32_local_address(lowering, asm_symbol_name(lowering->compiler, symbol->name));
    if (!ir_is_constant(pointer) && lowering->x86.local_slots[pointer])
        return mir_memory(MIR_FRAME, lowering->x86.local_slots[pointer]);
    return mir_memory(x86_32_value(lowering, pointer, IR_PTR), 0);
}

uint32_t x86_32_lea(Lowering *lowering, MirOperand memory) {
    uint32_t reg = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_LEA, mir_reg(reg), memory);
    return reg;
}

/* ---------------- stack ---------------- */

void x86_32_stack_adjust(Lowering *lowering, int64_t bytes) {
    if (!bytes) return;
    if (lowering->compiler->windows && bytes >= X86_STACK_PAGE) {
        MirOperand none = {0};
        uint32_t size = x86_32_number(lowering, (uint32_t)bytes);
        x86_32_emit(lowering, X86_32_PROBE_STACK, mir_reg(size), none);
        return;
    }
    x86_32_emit(lowering, bytes > 0 ? X86_32_SUB : X86_32_ADD, mir_reg(ESP),
               mir_immediate(bytes > 0 ? bytes : -bytes));
}

static void allocate_stack(Lowering *lowering, const IrInstruction *instruction, bool in_entry) {
    TypeLayout element = lowering->compiler->layouts[instruction->type];
    uint64_t align = instruction->extra ? instruction->extra : element.align, bytes;
    unsigned incoming_alignment = lowering->compiler->windows ? 4 : X86_32_STACK_ALIGNMENT;
    uint32_t result_register;
    MirOperand amount;

    if (!instruction->result || !stack_allocation_size(lowering->compiler, instruction, &bytes)) return;
    result_register = lowering->local_registers[instruction->result];
    if (in_entry && bytes && align <= incoming_alignment) {
        int64_t slot = mir_slot(lowering->machine, bytes, align);
        if (lowering->x86.definition_counts[instruction->result] == 1)
            lowering->x86.local_slots[instruction->result] = slot;
        x86_32_emit(lowering, X86_32_LEA, mir_reg(result_register), mir_memory(MIR_FRAME, slot));
        return;
    }

    if (align < X86_32_STACK_ALIGNMENT) align = X86_32_STACK_ALIGNMENT;
    if (bytes) {
        amount = mir_immediate((int64_t)bytes);
    } else {
        uint32_t size = x86_32_value(lowering, instruction->first, IR_ISIZE);
        if (element.size != 1)
            size = x86_32_binary(lowering, X86_32_IMUL, size, mir_immediate((int32_t)(uint32_t)element.size));
        amount = mir_reg(size);
    }
    /* Frame slots and incoming arguments stay based on ebp. Align the new
     * stack pointer for this allocation and any subsequent call. */
    if (lowering->compiler->windows && (!bytes || bytes + align > X86_STACK_PAGE)) {
        MirOperand none = {0};
        uint32_t target = x86_32_binary(lowering, X86_32_SUB, ESP, amount);
        target = x86_32_binary(lowering, X86_32_AND, target, mir_immediate(-(int64_t)align));
        uint32_t size = x86_32_binary(lowering, X86_32_SUB, ESP, mir_reg(target));
        x86_32_emit(lowering, X86_32_PROBE_STACK, mir_reg(size), none);
    } else {
        x86_32_emit(lowering, X86_32_SUB, mir_reg(ESP), amount);
        x86_32_emit(lowering, X86_32_AND, mir_reg(ESP), mir_immediate(-(int64_t)align));
        if (lowering->compiler->windows)
            x86_32_emit(lowering, X86_32_TEST, mir_memory(ESP, 0), mir_immediate(0));
    }
    x86_32_copy(lowering, result_register, ESP);
}

/* ---------------- integer arithmetic ---------------- */

static void lower_binary(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    uint32_t bits = wide_integer_bits(lowering->compiler, instruction->type);
    if (bits) {
        x86_32_wide_binary(lowering, instruction, opcode, bits);
        return;
    }
    uint32_t left = x86_32_value(lowering, instruction->first, instruction->type);
    MirOperand right = second_operand(lowering, instruction->second, instruction->type, RAW);
    x86_32_set_result(lowering, instruction, x86_32_binary(lowering, opcode, left, right));
}

void x86_32_one_operand_math(Lowering *lowering, int opcode, uint32_t operand, uint32_t uses) {
    MirOperand none = {0};
    MirInstruction *instruction = x86_32_emit(lowering, opcode, mir_reg(operand), none);
    instruction->implicit_uses = uses;
    instruction->implicit_definitions = BIT(EAX) | BIT(EDX);
}

static void lower_divide(Lowering *lowering, const IrInstruction *instruction, Division outputs) {
    bool is_signed = outputs.is_signed;
    uint32_t dividend = x86_32_extended(lowering, instruction->first, instruction->type, is_signed);
    uint32_t divisor = x86_32_extended(lowering, instruction->second, instruction->type, is_signed);

    x86_32_copy(lowering, EAX, dividend);
    if (is_signed) {
        MirInstruction *extend = x86_32_emit0(lowering, X86_32_CDQ);
        extend->implicit_uses = BIT(EAX);
        extend->implicit_definitions = BIT(EDX);
    } else {
        x86_32_emit(lowering, X86_32_MOV, mir_reg(EDX), mir_immediate(0));
    }
    x86_32_one_operand_math(lowering, is_signed ? X86_32_IDIV : X86_32_DIV, divisor,
                            BIT(EAX) | BIT(EDX));
    if (outputs.quotient) x86_32_set_result(lowering, outputs.quotient, EAX);
    if (outputs.remainder) x86_32_set_result(lowering, outputs.remainder, EDX);
}

static void lower_shift(Lowering *lowering, const IrInstruction *instruction, int opcode,
                        int extension) {
    uint32_t shifted = operand_reg(lowering, instruction->first, instruction->type, extension);
    uint64_t amount;
    MirOperand count;
    if (integer_constant(lowering->compiler, instruction->second, &amount)) {
        count = mir_immediate((int64_t)(amount & 31));
    } else {
        uint32_t count_register = operand_reg(
            lowering, instruction->second, instruction->type,
            x86_32_bits(lowering, instruction->type) < 8 ? ZERO : RAW);
        x86_32_emit(lowering, X86_32_COPY, mir_reg(ECX), mir_reg(count_register));
        count = mir_reg(ECX);
    }
    x86_32_set_result(lowering, instruction, x86_32_binary(lowering, opcode, shifted, count));
}

/* ---------------- comparisons ---------------- */

uint32_t x86_32_flag_value(Lowering *lowering, int condition) {
    MirOperand none = {0};
    uint32_t result = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_SETCC, mir_reg(result), none)->condition = (uint8_t)condition;
    return result;
}

static void lower_multiply_upper(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t bits = x86_32_bits(lowering, instruction->type);
    bool is_signed = instruction->opcode == IR_OP_SMULH || instruction->opcode == IR_OP_SMULOF;
    bool check_overflow = instruction->opcode == IR_OP_SMULOF || instruction->opcode == IR_OP_UMULOF;
    uint32_t left = x86_32_extended(lowering, instruction->first, instruction->type, is_signed);
    uint32_t right = x86_32_extended(lowering, instruction->second, instruction->type, is_signed);
    uint32_t upper = EDX;

    x86_32_copy(lowering, EAX, left);
    x86_32_one_operand_math(lowering, is_signed ? X86_32_IMUL1 : X86_32_MUL1, right, BIT(EAX));
    if (check_overflow && bits == 32) {
        x86_32_set_result(lowering, instruction, x86_32_flag_value(lowering, COND_O));
        return;
    }
    if (bits < 32) upper = x86_32_double_shift(lowering, false, EAX, EDX, mir_immediate(bits));
    if (check_overflow) {
        uint32_t expected = is_signed ? x86_32_extend_reg(lowering, EAX, bits, true)
                                      : x86_32_number(lowering, 0);
        if (is_signed) expected = x86_32_binary(lowering, X86_32_SAR, expected, mir_immediate(31));
        x86_32_emit(lowering, X86_32_CMP, mir_reg(upper), mir_reg(expected));
        upper = x86_32_flag_value(lowering, COND_NE);
    }
    x86_32_set_result(lowering, instruction, upper);
}

static void lower_add_sub_overflow(Lowering *lowering, const IrInstruction *instruction) {
    bool add = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_UADDOF;
    bool is_signed = instruction->opcode == IR_OP_SADDOF || instruction->opcode == IR_OP_SSUBOF;
    int64_t shift = 32 - x86_32_bits(lowering, instruction->type);
    uint32_t left = x86_32_value(lowering, instruction->first, instruction->type);
    uint32_t right = x86_32_value(lowering, instruction->second, instruction->type);

    /* Put the declared high bit at bit 31 so the hardware flags match the IR width. */
    if (shift) {
        left = x86_32_binary(lowering, X86_32_SHL, left, mir_immediate(shift));
        right = x86_32_binary(lowering, X86_32_SHL, right, mir_immediate(shift));
    }
    x86_32_binary(lowering, add ? X86_32_ADD : X86_32_SUB, left, mir_reg(right));
    x86_32_set_result(lowering, instruction, x86_32_flag_value(lowering, is_signed ? COND_O : COND_B));
}

static void lower_compare(Lowering *lowering, const IrInstruction *instruction) {
    int extension = ir_signed_order(instruction->opcode) ? SIGN : ZERO;
    uint32_t left = operand_reg(lowering, instruction->first, instruction->type, extension);
    x86_32_emit(lowering, X86_32_CMP, mir_reg(left),
                second_operand(lowering, instruction->second, instruction->type, extension));
    uint32_t value = x86_32_flag_value(lowering, x86_condition(instruction->opcode));
    x86_32_set_result(lowering, instruction, value);
}

static void test_bool(Lowering *lowering, IrOperand operand) {
    x86_32_emit(lowering, X86_32_TEST, mir_reg(x86_32_value(lowering, operand, IR_I1)),
               mir_immediate(1));
}

static void lower_select(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t if_true = x86_32_value(lowering, instruction->second, instruction->type),
             if_false = x86_32_value(lowering, instruction->third, instruction->type);
    uint32_t result = x86_32_new_reg(lowering);
    x86_32_copy(lowering, result, if_false);
    test_bool(lowering, instruction->first);
    x86_32_emit(lowering, X86_32_CMOV, mir_reg(result), mir_reg(if_true))->condition = COND_NE;
    x86_32_set_result(lowering, instruction, result);
}

static void lower_convert(Lowering *lowering, const IrInstruction *instruction) {
    /* The operand may be constant after folding. Read its type from the cast. */
    IrType from = instruction->type;
    uint32_t result;
    switch (instruction->opcode) {
    case IR_OP_ZEXT:
    case IR_OP_SEXT:
        result = x86_32_extended(lowering, instruction->first, from,
                                instruction->opcode == IR_OP_SEXT);
        break;
    default: /* trunc, ptrtoint, inttoptr, and a non-float bitcast (a float one is
              * intercepted earlier, by x86_32_lower_float: see lower_instruction) */
        result = x86_32_value(lowering, instruction->first, from);
        break;
    }
    x86_32_set_result(lowering, instruction, result);
}

/* only ever reached for a non-float type now: a float load is intercepted
 * earlier, by x86_32_lower_float (see lower_instruction). */
static void lower_load(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_32_address(lowering, instruction->first);
    uint32_t result_register =
        instruction->result ? lowering->local_registers[instruction->result] : x86_32_new_reg(lowering);
    uint64_t size = lowering->compiler->layouts[instruction->type].size;
    if (size == 1)
        x86_32_emit(lowering, X86_32_MOVZX8, mir_reg(result_register), memory);
    else if (size == 2)
        x86_32_emit(lowering, X86_32_MOVZX16, mir_reg(result_register), memory);
    else
        x86_32_emit(lowering, X86_32_MOV, mir_reg(result_register), memory);
}

/* only ever reached for a non-float type now: a float store is intercepted
 * earlier, by x86_32_lower_float (see lower_instruction). */
static void lower_store(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand memory = x86_32_address(lowering, instruction->second);
    uint64_t size = lowering->compiler->layouts[instruction->type].size;
    int opcode = size == 1 ? X86_32_MOVB : size == 2 ? X86_32_MOVW : X86_32_MOV;
    uint64_t value;
    if (integer_constant(lowering->compiler, instruction->first, &value)) {
        value = ir_truncate(value, x86_32_bits(lowering, instruction->type));
        x86_32_emit(lowering, opcode, memory, mir_immediate((int32_t)(uint32_t)value));
    } else {
        uint32_t bits = x86_32_bits(lowering, instruction->type);
        uint32_t source = x86_32_value(lowering, instruction->first, instruction->type);
        if (bits < size * 8) source = x86_32_extend_reg(lowering, source, bits, false);
        x86_32_emit(lowering, opcode, memory, mir_reg(source));
    }
}

void x86_32_copy_memory(Lowering *lowering, MirOperand destination, MirOperand source, uint64_t size) {
    if (size > 64) {
        uint32_t source_address = x86_32_lea(lowering, source);
        uint32_t destination_address = x86_32_lea(lowering, destination);
        uint32_t count = x86_32_number(lowering, (uint32_t)size);
        MirInstruction *copy;

        /* The i386 ABI keeps the direction flag clear. */
        x86_32_copy(lowering, ESI, source_address);
        x86_32_copy(lowering, EDI, destination_address);
        x86_32_copy(lowering, ECX, count);
        copy = x86_32_emit0(lowering, X86_32_REP_MOVSB);
        copy->implicit_uses = copy->implicit_definitions = BIT(ESI) | BIT(EDI) | BIT(ECX);
        return;
    }
    while (size) {
        int width = size >= 4 ? 4 : size >= 2 ? 2 : 1;
        int load = width == 4 ? X86_32_MOV : width == 2 ? X86_32_MOVZX16 : X86_32_MOVZX8;
        int store = width == 4 ? X86_32_MOV : width == 2 ? X86_32_MOVW : X86_32_MOVB;
        uint32_t value = x86_32_new_reg(lowering);
        x86_32_emit(lowering, load, mir_reg(value), source);
        x86_32_emit(lowering, store, destination, mir_reg(value));
        source = x86_32_at(source, width);
        destination = x86_32_at(destination, width);
        size -= (unsigned)width;
    }
}

static void lower_memory_block(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t arguments[3];
    uint64_t length;

    if (instruction->opcode == IR_OP_MEMCPY &&
        integer_constant(lowering->compiler, instruction->third, &length) && length <= 64) {
        MirOperand destination = x86_32_address(lowering, instruction->first);
        MirOperand source = x86_32_address(lowering, instruction->second);
        x86_32_copy_memory(lowering, destination, source, length);
        return;
    }
    arguments[0] = x86_32_value(lowering, instruction->first, IR_PTR);
    arguments[1] = instruction->opcode == IR_OP_MEMSET
                       ? x86_32_extended(lowering, instruction->second, IR_I8, false)
                       : x86_32_value(lowering, instruction->second, IR_PTR);
    arguments[2] = x86_32_value(lowering, instruction->third, IR_ISIZE);
    x86_32_call_words(lowering, ir_opcodes[instruction->opcode].name, arguments, 3);
}

static uint32_t field_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t offset = field_offset(lowering->compiler, instruction->type, instruction->extra);
    MirOperand base = x86_32_address(lowering, instruction->first);
    return x86_32_lea(lowering, x86_32_at(base, (int32_t)(uint32_t)offset));
}

static uint32_t element_pointer(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t element_size = instruction->opcode == IR_OP_PTRADD
                                ? 1
                                : (uint32_t)lowering->compiler->layouts[instruction->type].size;
    uint64_t index;
    uint32_t offset_register, base;

    /* Address arithmetic uses the low 32 bits, including negative offsets. */
    if (integer_constant(lowering->compiler, instruction->second, &index)) {
        int32_t bytes = (int32_t)((uint32_t)index * element_size);
        MirOperand address = x86_32_address(lowering, instruction->first);
        return x86_32_lea(lowering, x86_32_at(address, bytes));
    }
    offset_register = x86_32_value(lowering, instruction->second, IR_ISIZE);
    if (element_size != 1)
        offset_register = x86_32_binary(lowering, X86_32_IMUL, offset_register,
                                        mir_immediate((int32_t)element_size));
    base = x86_32_value(lowering, instruction->first, IR_PTR);
    return x86_32_binary(lowering, X86_32_ADD, base, mir_reg(offset_register));
}

static void lower_tls_address(Lowering *lowering, const IrInstruction *instruction) {
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    MirOperand descriptor = {.kind = MIR_SYMBOL, .symbol = symbol->name, .relocation = MIR_TLSGD};
    MirOperand none = {0};
    MirInstruction *call;
    if (lowering->compiler->windows) {
        uint32_t index = x86_32_new_reg(lowering), block = x86_32_new_reg(lowering);
        MirOperand entry = mir_memory(block, 0);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(index), x86_32_local_address(lowering, "__tls_index"));
        x86_32_emit(lowering, X86_32_TLS_ARRAY, mir_reg(block), none);
        entry.index = index;
        entry.scale = 4;
        x86_32_emit(lowering, X86_32_MOV, mir_reg(block), entry);
        entry = mir_memory(block, 0);
        entry.symbol = asm_symbol_name(lowering->compiler, symbol->name);
        entry.relocation = MIR_SECREL;
        x86_32_set_result(lowering, instruction, x86_32_lea(lowering, entry));
        return;
    }
    x86_32_copy(lowering, EBX, got_pointer(lowering));
    /* Keep the TLS descriptor address and resolver call adjacent for linker relaxation. */
    call = x86_32_emit(lowering, X86_32_TLS_GD, descriptor, none);
    call->implicit_uses = BIT(EBX);
    call->implicit_definitions = BIT(EAX) | BIT(ECX) | BIT(EDX);
    x86_32_set_result(lowering, instruction, EAX);
}

static void switch_cases(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, instruction->type);
    uint32_t bits = wide_bits ? wide_bits : x86_32_bits(lowering, instruction->type), case_index;
    uint32_t value = 0;
    WordRegs wide_value = {0};
    if (wide_bits)
        wide_value = x86_32_wide_value(lowering, instruction->first, wide_bits);
    else
        value = x86_32_extended(lowering, instruction->first, instruction->type, false);

    for (case_index = 0; case_index < instruction->count; case_index++) {
        const IrCase *switch_case = &lowering->function->cases.data[instruction->extra + case_index];
        if (wide_bits) {
            int condition = x86_32_case_condition(lowering, wide_value, switch_case, bits);
            lower_branch_out(lowering, condition, mir_pending_block(switch_case->block));
            continue;
        }
        uint64_t low = ir_truncate(switch_case->low.low, bits);
        uint64_t span = ir_truncate(switch_case->high.low - switch_case->low.low, bits);
        uint32_t tested = value;
        uint64_t compared = span ? span : low;
        if (span && low) { /* lo..hi is (value - lo) <= hi - lo, unsigned */
            tested = x86_32_binary(lowering, X86_32_SUB, value, mir_immediate((int32_t)(uint32_t)low));
            if (ir_truncate(switch_case->high.low, bits) < low)
                tested = x86_32_extend_reg(lowering, tested, bits, false);
        }
        x86_32_emit(lowering, X86_32_CMP, mir_reg(tested), mir_immediate((int32_t)(uint32_t)compared));
        lower_branch_out(lowering, span ? COND_BE : COND_E, mir_pending_block(switch_case->block));
    }
    lower_jump(lowering, mir_pending_block(instruction->second));
}

static void lower_branch(Lowering *lowering, const IrInstruction *instruction) {
    uint64_t value;
    if (integer_constant(lowering->compiler, instruction->first, &value)) {
        lower_jump(lowering, mir_pending_block((value & 1) ? instruction->second : instruction->third));
        return;
    }
    test_bool(lowering, instruction->first);
    lower_flag_branch(lowering, COND_NE, mir_pending_block(instruction->second),
                 mir_pending_block(instruction->third));
}

/* ---------------- instruction dispatch ---------------- */

static void lower_instruction(Lowering *lowering, const IrInstruction *instruction, bool in_entry) {
    if (x86_32_lower_wide(lowering, instruction)) return;
    if (x86_32_lower_float(lowering, instruction)) return;
    if (ir_is_comparison(instruction->opcode)) {
        lower_compare(lowering, instruction);
        return;
    }
    if (ir_is_cast(instruction->opcode)) {
        lower_convert(lowering, instruction);
        return;
    }
    switch (instruction->opcode) {
    case IR_OP_ADD: lower_binary(lowering, instruction, X86_32_ADD); break;
    case IR_OP_SUB: lower_binary(lowering, instruction, X86_32_SUB); break;
    case IR_OP_MUL: lower_binary(lowering, instruction, X86_32_IMUL); break;
    case IR_OP_AND: lower_binary(lowering, instruction, X86_32_AND); break;
    case IR_OP_OR: lower_binary(lowering, instruction, X86_32_OR); break;
    case IR_OP_XOR: lower_binary(lowering, instruction, X86_32_XOR); break;
    case IR_OP_SHL: lower_shift(lowering, instruction, X86_32_SHL, RAW); break;
    case IR_OP_LSHR: lower_shift(lowering, instruction, X86_32_SHR, ZERO); break;
    case IR_OP_ASHR: lower_shift(lowering, instruction, X86_32_SAR, SIGN); break;
    case IR_OP_COPY:
        x86_32_set_result(lowering, instruction, x86_32_value(lowering, instruction->first, instruction->type));
        break;
    case IR_OP_SELECT: lower_select(lowering, instruction); break;
    case IR_OP_CTZ:
    case IR_OP_CLZ:
    case IR_OP_POPCOUNT:
    case IR_OP_BSWAP: x86_32_bit_operation(lowering, instruction); break;
    case IR_OP_SADDOF:
    case IR_OP_UADDOF:
    case IR_OP_SSUBOF:
    case IR_OP_USUBOF: lower_add_sub_overflow(lowering, instruction); break;
    case IR_OP_SMULH:
    case IR_OP_UMULH:
    case IR_OP_SMULOF:
    case IR_OP_UMULOF: lower_multiply_upper(lowering, instruction); break;
    case IR_OP_ATOMIC_LOAD:
    case IR_OP_ATOMIC_STORE:
    case IR_OP_ATOMIC_ADD:
    case IR_OP_ATOMIC_SUB:
    case IR_OP_ATOMIC_AND:
    case IR_OP_ATOMIC_OR:
    case IR_OP_ATOMIC_XOR:
    case IR_OP_ATOMIC_XCHG:
    case IR_OP_CMPXCHG:
    case IR_OP_FENCE: x86_32_atomic(lowering, instruction); break;
    case IR_OP_ALLOCA: allocate_stack(lowering, instruction, in_entry); break;
    case IR_OP_LOAD: lower_load(lowering, instruction); break;
    case IR_OP_STORE: lower_store(lowering, instruction); break;
    case IR_OP_MEMCPY:
    case IR_OP_MEMMOVE:
    case IR_OP_MEMSET: lower_memory_block(lowering, instruction); break;
    case IR_OP_FIELDPTR: x86_32_set_result(lowering, instruction, field_pointer(lowering, instruction)); break;
    case IR_OP_ELEMPTR:
    case IR_OP_PTRADD: x86_32_set_result(lowering, instruction, element_pointer(lowering, instruction)); break;
    case IR_OP_TLSADDR: lower_tls_address(lowering, instruction); break;
    case IR_OP_CALL: x86_32_call(lowering, instruction); break;
    case IR_OP_VASTART: x86_32_vastart(lowering, instruction); break;
    case IR_OP_VAARG: x86_32_vaarg(lowering, instruction); break;
    case IR_OP_ASM: x86_32_asm(lowering, instruction); break;
    case IR_OP_JMP: lower_jump(lowering, mir_pending_block(instruction->second)); break;
    case IR_OP_BR: lower_branch(lowering, instruction); break;
    case IR_OP_SWITCH: switch_cases(lowering, instruction); break;
    case IR_OP_RET: x86_32_return(lowering, instruction); break;
    case IR_OP_TRAP:
    case IR_OP_UNREACHABLE: x86_32_emit0(lowering, X86_32_UD2); break;
    default:
        compile_error(lowering->compiler, lowering->line, "'%s' is not supported yet on x86-32",
                      ir_opcodes[instruction->opcode].name);
        break;
    }
}

/* ---------------- phi ---------------- */

static void move_phi(Lowering *lowering, IrOperand result, IrOperand input) {
    IrType type = lowering->function->locals.data[result].type;
    uint32_t bits = x86_32_float_bits(type);
    if (bits) {
        MirOperand temp = mir_memory(MIR_FRAME, lowering->x86.float_phi_slots[result]);
        MirOperand dest = input ? temp : mir_memory(MIR_FRAME, lowering->x86.local_slots[result]);
        x86_32_float_copy(lowering, dest, input ? x86_32_float_address(lowering, input, type) : temp, bits);
        return;
    }
    uint32_t temp = lowering->phis.registers[result];
    uint32_t dest = input ? temp : lowering->local_registers[result];
    uint32_t wide = wide_integer_bits(lowering->compiler, type);
    if (wide) {
        uint32_t count = x86_32_word_count(wide);
        WordRegs source = input ? x86_32_wide_value(lowering, input, wide) : x86_32_wide_regs(temp, count);
        x86_32_wide_copy(lowering, dest, source, count);
    } else {
        x86_32_copy(lowering, dest, input ? x86_32_value(lowering, input, type) : temp);
    }
}

/* ---------------- function ---------------- */

void x86_32_lower(Compiler *compiler, const IrSymbol *symbol, MirFunction *machine) {
    static const LowerOps ops = {
        .jump = X86_32_JMP, .branch = X86_32_JCC,
        .value = x86_32_value, .copy = x86_32_copy, .move_phi = move_phi,
        .divide_scalar = lower_divide, .divide_words = x86_32_wide_division,
        .binary = lower_two_address, .add = X86_32_ADD, .sub = X86_32_SUB,
        .shr = X86_32_SHR, .bit_and = X86_32_AND, .mul = X86_32_IMUL
    };
    const IrFunction *function = symbol->function;
    Arena *arena = &machine->arena;
    size_t local_count = function->locals.length;
    Lowering lowering;
    lower_init(&lowering, compiler, symbol, machine, &ops);
    lower_count_locals(&lowering, COUNT_DEFINITIONS);
    lowering.x86.local_slots = arena_alloc(arena, local_count * sizeof *lowering.x86.local_slots);
    for (uint32_t index = 1; index < local_count; index++) {
        uint32_t bytes = x86_32_float_bits(function->locals.data[index].type) / 8;
        if (!bytes) continue;
        lowering.x86.local_slots[index] = mir_slot(machine, bytes, bytes);
        if (!lowering.phis.registers || !lowering.phis.registers[index]) continue;
        if (!lowering.x86.float_phi_slots)
            lowering.x86.float_phi_slots = arena_alloc(arena, local_count * sizeof *lowering.x86.float_phi_slots);
        lowering.x86.float_phi_slots[index] = mir_slot(machine, bytes, bytes);
    }
    x86_32_entry(&lowering);
    lower_blocks(&lowering, NULL, lower_instruction, NULL);
}
