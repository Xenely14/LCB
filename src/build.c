/* C API for building IR. See build.h. */
#include <string.h>

#include "build.h"

uint32_t ir_build_find_symbol(IrModule *module, const char *name, size_t length, uint32_t line) {
    MapSlot *slot = map_intern(&module->arena, &module->symbol_names, name, length);
    if (!slot->value) {
        IrSymbol symbol = {.name = slot->key, .line = line};
        VECTOR_PUSH(&module->arena, module->symbols, symbol);
        slot->value = module->symbols.length;
    }
    return slot->value - 1;
}

const char *ir_build_declare(IrModule *module, const char *name, size_t length, int kind,
                             uint8_t flags, uint32_t line, uint32_t *out_index) {
    uint32_t index = ir_build_find_symbol(module, name, length, line);
    if (out_index) *out_index = index;
    if (module->symbols.data[index].kind != IR_SYMBOL_UNKNOWN) return "symbol is already declared";
    module->symbols.data[index].kind = (uint8_t)kind;
    module->symbols.data[index].flags = flags;
    module->symbols.data[index].line = line;
    ir_add_item(module, false, index);
    return NULL;
}

IrFunction *ir_build_function(IrModule *module, uint32_t symbol) {
    IrFunction *function = arena_alloc(&module->arena, sizeof *function);
    IrLocal dummy = {0};
    VECTOR_PUSH(&module->arena, function->locals, dummy); /* index 0 means "no local" */
    module->symbols.data[symbol].function = function;
    return function;
}

IrOperand ir_build_local(IrModule *module, IrFunction *function, const char *name) {
    IrLocal local = {0};
    local.name = name ? arena_strndup(&module->arena, name, strlen(name))
                      : arena_printf(&module->arena, "t%u", (unsigned)function->locals.length);
    VECTOR_PUSH(&module->arena, function->locals, local);
    return function->locals.length - 1;
}

IrOperand ir_build_parameter(IrModule *module, IrFunction *function, IrType type, uint8_t extension,
                             bool valist, const char *name) {
    IrParameter parameter = {0};
    parameter.type = type;
    parameter.extension = extension;
    parameter.valist = valist;
    parameter.local = name ? ir_build_local(module, function, name) : IR_NONE;
    VECTOR_PUSH(&module->arena, function->parameters, parameter);
    return parameter.local;
}

uint32_t ir_build_block(IrModule *module, IrFunction *function, const char *name) {
    IrBlock block = {0};
    block.name = name ? arena_strndup(&module->arena, name, strlen(name))
                      : arena_printf(&module->arena, "b%u", (unsigned)function->blocks.length);
    block.defined = true;
    VECTOR_PUSH(&module->arena, function->blocks, block);
    return function->blocks.length - 1;
}

IrOperand ir_build_instruction(IrModule *module, IrFunction *function, uint32_t block,
                               IrInstruction instruction) {
    const IrOpcodeInfo *info = &ir_opcodes[instruction.opcode];
    if (!instruction.result && info->result_kind != '-' &&
        !ir_opcode_may_ignore_result(instruction.opcode))
        instruction.result = ir_build_local(module, function, NULL);
    VECTOR_PUSH(&module->arena, function->blocks.data[block].instructions, instruction);
    return instruction.result;
}

IrOperand ir_build_binary(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                          IrType type, IrOperand first, IrOperand second, IrOperand result,
                          uint32_t line) {
    IrInstruction instruction = {.opcode = (uint16_t)opcode, .type = type, .first = first,
                                 .second = second, .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_unary(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                         IrType type, IrOperand first, IrOperand result, uint32_t line) {
    return ir_build_binary(module, function, block, opcode, type, first, IR_NONE, result, line);
}

IrOperand ir_build_cast(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                        IrType from, IrType to, IrOperand first, IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = (uint16_t)opcode, .type = from, .extra = to, .first = first,
                                 .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_select(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                          IrOperand condition, IrOperand if_true, IrOperand if_false,
                          IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_SELECT, .type = type, .first = condition,
                                 .second = if_true, .third = if_false, .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_alloca(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                          IrOperand count, uint32_t align, IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_ALLOCA, .type = type, .first = count, .extra = align,
                                 .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_load(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                        IrOperand pointer, bool is_volatile, uint32_t align, IrOperand result,
                        uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_LOAD, .type = type, .first = pointer, .extra = align,
                                 .flags = is_volatile ? IR_FLAG_VOLATILE : 0, .result = result,
                                 .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

void ir_build_store(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                    IrOperand value, IrOperand pointer, bool is_volatile, uint32_t align,
                    uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_STORE, .type = type, .first = value,
                                 .second = pointer, .extra = align,
                                 .flags = is_volatile ? IR_FLAG_VOLATILE : 0, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_mem(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                  IrOperand first, IrOperand second, IrOperand third, uint32_t line) {
    IrInstruction instruction = {.opcode = (uint16_t)opcode, .first = first, .second = second,
                                 .third = third, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_fieldptr(IrModule *module, IrFunction *function, uint32_t block,
                            IrType aggregate_type, IrOperand pointer, uint32_t field,
                            IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_FIELDPTR, .type = aggregate_type, .first = pointer,
                                 .extra = field, .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_elemptr(IrModule *module, IrFunction *function, uint32_t block,
                           IrType element_type, IrOperand pointer, IrOperand index,
                           IrOperand result, uint32_t line) {
    return ir_build_binary(module, function, block, IR_OP_ELEMPTR, element_type, pointer, index, result, line);
}

IrOperand ir_build_ptradd(IrModule *module, IrFunction *function, uint32_t block, IrOperand pointer,
                          IrOperand byte_offset, IrOperand result, uint32_t line) {
    return ir_build_binary(module, function, block, IR_OP_PTRADD, IR_VOID, pointer, byte_offset, result, line);
}

IrOperand ir_build_tlsaddr(IrModule *module, IrFunction *function, uint32_t block, IrOperand symbol,
                           IrOperand result, uint32_t line) {
    return ir_build_unary(module, function, block, IR_OP_TLSADDR, IR_VOID, symbol, result, line);
}

IrOperand ir_build_atomic_load(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                               IrOperand pointer, uint8_t order, IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_ATOMIC_LOAD, .type = type, .first = pointer,
                                 .mode = order, .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

void ir_build_atomic_store(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                           IrOperand value, IrOperand pointer, uint8_t order, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_ATOMIC_STORE, .type = type, .first = value,
                                 .second = pointer, .mode = order, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_atomic_rmw(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                              IrType type, IrOperand pointer, IrOperand value, uint8_t order,
                              IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = (uint16_t)opcode, .type = type, .first = pointer,
                                 .second = value, .mode = order, .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_cmpxchg(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                           IrOperand pointer, IrOperand expected, IrOperand desired, uint8_t order,
                           IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_CMPXCHG, .type = type, .first = pointer,
                                 .second = expected, .third = desired, .mode = order, .result = result,
                                 .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

void ir_build_fence(IrModule *module, IrFunction *function, uint32_t block, uint8_t order,
                    uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_FENCE, .mode = order, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_vastart(IrModule *module, IrFunction *function, uint32_t block, IrOperand valist,
                      uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_VASTART, .first = valist, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_vaarg(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                         IrOperand valist, IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_VAARG, .type = type, .first = valist,
                                 .result = result, .line = line};
    return ir_build_instruction(module, function, block, instruction);
}

void ir_build_jmp(IrModule *module, IrFunction *function, uint32_t block, uint32_t target,
                  uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_JMP, .second = target, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_br(IrModule *module, IrFunction *function, uint32_t block, IrOperand condition,
                 uint32_t if_true, uint32_t if_false, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_BR, .first = condition, .second = if_true,
                                 .third = if_false, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_ret(IrModule *module, IrFunction *function, uint32_t block, IrOperand value,
                  uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_RET, .first = value, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_trap(IrModule *module, IrFunction *function, uint32_t block, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_TRAP, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

void ir_build_unreachable(IrModule *module, IrFunction *function, uint32_t block, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_UNREACHABLE, .line = line};
    ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_call(IrModule *module, IrFunction *function, uint32_t block, uint8_t convention,
                        IrType type, uint8_t extension, IrOperand environment, IrOperand callee,
                        const IrArgument *arguments, uint32_t argument_count, uint32_t fixed_count,
                        IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_CALL, .mode = convention, .type = type,
                                 .first = callee, .second = environment, .extra = function->arguments.length,
                                 .count = argument_count, .result = result, .line = line};
    uint32_t index;
    if (extension == IR_EXTENSION_SEXT) instruction.flags |= IR_FLAG_SEXT;
    if (extension == IR_EXTENSION_ZEXT) instruction.flags |= IR_FLAG_ZEXT;
    for (index = 0; index < argument_count; index++)
        VECTOR_PUSH(&module->arena, function->arguments, arguments[index]);
    if (fixed_count < argument_count || fixed_count == IR_VARIADIC_EMPTY) {
        instruction.flags |= IR_FLAG_VARIADIC;
        instruction.third = fixed_count == IR_VARIADIC_EMPTY ? argument_count : fixed_count;
    }
    return ir_build_instruction(module, function, block, instruction);
}

void ir_build_switch(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                     IrOperand value, uint32_t default_block, const IrCase *cases,
                     uint32_t case_count, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_SWITCH, .type = type, .line = line,
                                 .first = value, .second = default_block,
                                 .extra = function->cases.length, .count = case_count};
    uint32_t index;
    for (index = 0; index < case_count; index++)
        VECTOR_PUSH(&module->arena, function->cases, cases[index]);
    ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_phi(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                       const IrIncoming *incoming, uint32_t incoming_count, IrOperand result,
                       uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_PHI, .type = type, .line = line, .result = result,
                                 .extra = function->incoming.length, .count = incoming_count};
    uint32_t index;
    for (index = 0; index < incoming_count; index++)
        VECTOR_PUSH(&module->arena, function->incoming, incoming[index]);
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_build_asm(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                      IrAsm inline_asm, IrOperand result, uint32_t line) {
    IrInstruction instruction = {.opcode = IR_OP_ASM, .type = type, .extra = function->inline_asms.length,
                                 .result = result, .line = line};
    VECTOR_PUSH(&module->arena, function->inline_asms, inline_asm);
    return ir_build_instruction(module, function, block, instruction);
}

IrOperand ir_const_int(IrModule *module, Int128 value, bool negative) {
    IrConstant constant = {.kind = IR_CONSTANT_INT, .value = value, .negative = negative};
    return ir_add_constant(module, &constant);
}

IrOperand ir_const_i64(IrModule *module, int64_t value) {
    Int128 extended = {(uint64_t)value, value < 0 ? UINT64_MAX : 0};
    return ir_const_int(module, extended, value < 0);
}

IrOperand ir_const_bool(IrModule *module, bool value) {
    IrConstant constant = {.kind = IR_CONSTANT_BOOL, .value.low = value};
    return ir_add_constant(module, &constant);
}

IrOperand ir_const_float(IrModule *module, double value) {
    IrConstant constant = {.kind = IR_CONSTANT_FLOAT, .float_value = value};
    return ir_add_constant(module, &constant);
}

IrOperand ir_const_symbol(IrModule *module, uint32_t symbol) {
    IrConstant constant = {.kind = IR_CONSTANT_SYMBOL, .index = symbol};
    return ir_add_constant(module, &constant);
}

IrOperand ir_const_cstring(IrModule *module, const char *text, uint32_t length) {
    IrConstant constant = {0};
    constant.kind = IR_CONSTANT_C_STRING;
    constant.text = arena_strndup(&module->arena, text, length);
    constant.length = length;
    return ir_add_constant(module, &constant);
}
