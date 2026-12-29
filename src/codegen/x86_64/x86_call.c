/* Calling conventions: System V and Microsoft x64.
 *
 * ArgumentPlace describes where each argument goes. Both the caller and the
 * callee prologue use it, so the rules are written once. */
#include <string.h>

#include "x86_lower.h"

typedef struct {
    uint8_t reg;    /* physical register */
    uint8_t size;   /* bytes of the value in it */
    uint8_t offset; /* from which byte of the structure */
} Part;

typedef struct {
    Part parts[2];
    int part_count;  /* 0 means the value is on the stack */
    uint64_t offset; /* offset in the stack area */
    bool indirect;   /* Win64: the address of a copy is passed instead of the structure */
} ArgumentPlace;

typedef struct {
    const X86Abi *abi;
    uint32_t ints_used,
        floats_used; /* registers taken; in Win64 ints_used is the argument position */
    uint64_t stack_size;
} ArgumentSlots;

static bool aggregate(const Lowering *lowering, IrType type) {
    return ir_type_is_aggregate(lowering->compiler->module, type);
}

static bool is_register(IrType type, uint32_t reg) {
    return (reg >= MIR_FIRST_FLOAT) == ir_type_is_float(type);
}

static bool win_by_value(uint64_t size) { return size == 1 || size == 2 || size == 4 || size == 8; }

/* ---------------- eightbyte classification for System V ---------------- */

enum { NONE, SSE, INTEGER };

/* Class of each of the two eightbytes; false means passing in memory. */
static bool classify(const Lowering *lowering, IrType type, uint64_t offset, uint8_t *classes) {
    const IrTypeInfo *type_info = &lowering->compiler->module->types.data[type];
    TypeLayout layout = lowering->compiler->layouts[type];
    uint64_t index;

    if (!layout.size) return true;
    if (type_info->kind == IR_KIND_STRUCT || type_info->kind == IR_KIND_UNION) {
        for (index = 0; index < type_info->field_count; index++)
            if (!classify(lowering, type_info->fields[index],
                          offset + field_offset(lowering->compiler, type, (uint32_t)index),
                          classes))
                return false;
    } else if (type_info->kind == IR_KIND_ARRAY) {
        uint64_t element_size = lowering->compiler->layouts[type_info->element].size;
        for (index = 0; element_size && index < type_info->count; index++)
            if (!classify(lowering, type_info->element, offset + index * element_size, classes))
                return false;
    } else {
        if (offset % layout.align) return false; /* unaligned field */
        for (index = offset / 8; index <= (offset + layout.size - 1) / 8; index++) {
            if (!ir_type_is_float(type))
                classes[index] = INTEGER;
            else if (classes[index] == NONE)
                classes[index] = SSE;
        }
    }
    return true;
}

/* Splits a value over registers from the given lists; false if it does not fit. */
static bool split(const Lowering *lowering, IrType type, const uint8_t *int_registers,
                  uint32_t int_limit, const uint8_t *float_registers, uint32_t float_limit,
                  uint32_t *ints_used, uint32_t *floats_used, ArgumentPlace *place) {
    uint64_t size = lowering->compiler->layouts[type].size;
    uint8_t classes[2] = {NONE, NONE};
    uint32_t ints_needed, floats_needed, eightbyte;

    if (size > 16 || !classify(lowering, type, 0, classes)) return false;
    ints_needed = (classes[0] == INTEGER) + (classes[1] == INTEGER);
    floats_needed = (classes[0] == SSE) + (classes[1] == SSE);
    if (*ints_used + ints_needed > int_limit || *floats_used + floats_needed > float_limit)
        return false;
    for (eightbyte = 0; eightbyte < 2; eightbyte++) {
        Part *part = &place->parts[place->part_count];
        if (classes[eightbyte] == NONE) continue;
        part->reg = classes[eightbyte] == INTEGER ? int_registers[(*ints_used)++]
                                                  : float_registers[(*floats_used)++];
        part->offset = (uint8_t)(8 * eightbyte);
        part->size = (uint8_t)(size - 8 * eightbyte < 8 ? size - 8 * eightbyte : 8);
        place->part_count++;
    }
    return true;
}

static void in_register(ArgumentPlace *place, uint32_t reg, uint64_t size) {
    place->parts[0].reg = (uint8_t)reg;
    place->parts[0].size = (uint8_t)size;
    place->part_count = 1;
}

static ArgumentPlace place_argument(const Lowering *lowering, ArgumentSlots *slots, IrType type) {
    const X86Abi *abi = slots->abi;
    uint64_t size = lowering->compiler->layouts[type].size;
    bool is_float = ir_type_is_float(type);
    ArgumentPlace place;

    memset(&place, 0, sizeof place);
    if (abi->positional) { /* every argument takes exactly one eightbyte */
        uint32_t position = slots->ints_used++;
        place.indirect = (aggregate(lowering, type) && !win_by_value(size)) ||
                          wide_integer_bits(lowering->compiler, type) != 0;
        if (position < 4)
            in_register(&place,
                        is_float ? abi->float_registers[position] : abi->int_registers[position],
                        place.indirect ? 8 : size);
        place.offset = 8 * (uint64_t)position;
        if (slots->stack_size < 8 * (uint64_t)position + 8)
            slots->stack_size = 8 * (uint64_t)position + 8;
        return place;
    }
    if (aggregate(lowering, type) || wide_integer_bits(lowering->compiler, type)) {
        if (split(lowering, type, abi->int_registers, abi->int_register_count, abi->float_registers,
                  abi->float_register_count, &slots->ints_used, &slots->floats_used, &place) &&
            place.part_count)
            return place;
    } else if (is_float ? slots->floats_used < abi->float_register_count
                        : slots->ints_used < abi->int_register_count) {
        in_register(&place,
                    is_float ? abi->float_registers[slots->floats_used++]
                             : abi->int_registers[slots->ints_used++],
                    size);
        return place;
    }
    slots->stack_size =
        round_up(slots->stack_size, lowering->compiler->layouts[type].align > 8 ? 16 : 8);
    place.offset = slots->stack_size;
    slots->stack_size += round_up(size, 8);
    return place;
}

/* Registers of a structure result; part_count == 0 means a hidden pointer. */
static ArgumentPlace place_result(const Lowering *lowering, const X86Abi *abi, IrType type) {
    static const uint8_t int_registers[] = {RAX, RDX}, float_registers[] = {XMM0, XMM0 + 1};
    uint32_t ints_used = 0, floats_used = 0;
    ArgumentPlace place;
    memset(&place, 0, sizeof place);
    if (!abi->positional)
        split(lowering, type, int_registers, 2, float_registers, 2, &ints_used, &floats_used,
              &place);
    else if (win_by_value(lowering->compiler->layouts[type].size))
        in_register(&place, RAX, lowering->compiler->layouts[type].size);
    return place;
}

static ArgumentSlots first_slot(const X86Abi *abi) {
    ArgumentSlots slots;
    memset(&slots, 0, sizeof slots);
    slots.abi = abi;
    slots.stack_size = abi->positional ? WIN64_HOME_SIZE : 0;
    return slots;
}

static uint64_t clobbered(const X86Abi *abi) {
    return ~abi->callee_saved & ~(BIT64(RSP) | BIT64(RBP));
}

/* ---------------- parts of structures ---------------- */

static uint32_t load_part(Lowering *lowering, MirOperand memory, const Part *part) {
    if (part->reg >= MIR_FIRST_FLOAT) {
        uint32_t reg = lower_new_reg(lowering, MIR_FLOAT);
        lower_emit(lowering, X86_FMOV, part->size > 4 ? 8 : 4, mir_reg(reg),
                 x86_at(memory, part->offset));
        return reg;
    }
    return x86_load_bytes(lowering, x86_at(memory, part->offset), part->size);
}

/* Slot for a structure assembled from registers: a multiple of 8 bytes. */
static int64_t aggregate_slot(Lowering *lowering, IrType type) {
    TypeLayout layout = lowering->compiler->layouts[type];
    return mir_slot(lowering->machine, layout.size ? round_up(layout.size, 8) : 8,
                    layout.align > 8 ? layout.align : 8);
}

static void store_part(Lowering *lowering, int64_t slot, const Part *part, uint32_t value) {
    MirOperand memory = mir_memory(MIR_FRAME, slot + part->offset);
    if (part->reg >= MIR_FIRST_FLOAT)
        lower_emit(lowering, X86_FMOV, part->size > 4 ? 8 : 4, memory, mir_reg(value));
    else
        lower_emit(lowering, X86_MOV, 8, memory, mir_reg(value));
}

static void load_wide(Lowering *lowering, MirOperand memory, uint32_t lo) {
    lower_emit(lowering, X86_MOV, 8, mir_reg(lo), memory);
    lower_emit(lowering, X86_MOV, 8, mir_reg(lo + 1), x86_at(memory, 8));
}

static MirOperand wide_temporary(Lowering *lowering, WideReg value, uint32_t bits) {
    MirOperand memory = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 16, 16));
    value.hi = x86_extend_reg(lowering, value.hi, bits - 64, false, 8);
    lower_emit(lowering, X86_MOV, 8, memory, mir_reg(value.lo));
    lower_emit(lowering, X86_MOV, 8, x86_at(memory, 8), mir_reg(value.hi));
    return memory;
}

/* ---------------- prologue ---------------- */

static void receive_parameter(Lowering *lowering, const IrParameter *parameter,
                              const ArgumentPlace *place) {
    uint32_t destination = lowering->local_registers[parameter->local], part_index;
    MirOperand incoming = mir_memory(MIR_ARGUMENTS, (int64_t)place->offset);

    if (parameter->valist && lowering->x86.abi->positional) {
        /* there va_list is the pointer itself: the parameter is the address of its home */
        if (place->part_count)
            lower_emit(lowering, X86_MOV, 8, incoming, mir_reg(place->parts[0].reg));
        lower_emit(lowering, X86_LEA, 8, mir_reg(destination), incoming);
    } else if (place->indirect) {
        uint32_t pointer = place->part_count ? place->parts[0].reg : lower_new_reg(lowering, MIR_INT);
        if (!place->part_count) lower_emit(lowering, X86_MOV, 8, mir_reg(pointer), incoming);
        if (wide_integer_bits(lowering->compiler, parameter->type))
            load_wide(lowering, mir_memory(pointer, 0), destination);
        else
            x86_copy(lowering, destination, pointer);
    } else if (aggregate(lowering, parameter->type)) {
        int64_t slot;
        if (!place->part_count) { /* the copy is already on the stack */
            lower_emit(lowering, X86_LEA, 8, mir_reg(destination), incoming);
            return;
        }
        slot = aggregate_slot(lowering, parameter->type);
        for (part_index = 0; part_index < (uint32_t)place->part_count; part_index++)
            store_part(lowering, slot, &place->parts[part_index], place->parts[part_index].reg);
        if (lowering->x86.definition_counts[parameter->local] == 1)
            x86_save_address(lowering, parameter->local, mir_memory(MIR_FRAME, slot));
        lower_emit(lowering, X86_LEA, 8, mir_reg(destination), mir_memory(MIR_FRAME, slot));
    } else if (wide_integer_bits(lowering->compiler, parameter->type)) {
        if (place->part_count) {
            WideReg registers = {place->parts[0].reg, place->parts[1].reg};
            wide_copy(lowering, wide_pair(destination), registers);
        } else {
            load_wide(lowering, incoming, destination);
        }
    } else if (place->part_count) {
        x86_copy(lowering, destination, place->parts[0].reg);
    } else if (ir_type_is_float(parameter->type)) {
        lower_emit(lowering, X86_FMOV, parameter->type == IR_F32 ? 4 : 8, mir_reg(destination),
                 incoming);
    } else {
        lower_emit(lowering, X86_MOV, 8, mir_reg(destination), incoming);
    }
}

/* Variadic: registers with unnamed arguments are stored to memory. */
static void save_variadic(Lowering *lowering, const ArgumentSlots *slots) {
    uint32_t index;
    lowering->x86.named_ints = slots->ints_used;
    lowering->x86.named_floats = slots->floats_used;
    lowering->x86.named_stack = slots->stack_size;
    if (slots->abi->positional) { /* into the space the caller reserved below the stack arguments */
        for (index = slots->ints_used; index < 4; index++)
            lower_emit(lowering, X86_MOV, 8, mir_memory(MIR_ARGUMENTS, 8 * (int64_t)index),
                     mir_reg(slots->abi->int_registers[index]));
        return;
    }
    lowering->x86.vararg_area = mir_slot(lowering->machine, SYSV_SAVE_SIZE, 16);
    for (index = slots->ints_used; index < slots->abi->int_register_count; index++)
        lower_emit(lowering, X86_MOV, 8,
                 mir_memory(MIR_FRAME, lowering->x86.vararg_area + 8 * (int64_t)index),
                 mir_reg(slots->abi->int_registers[index]));
    for (index = slots->floats_used; index < slots->abi->float_register_count; index++)
        lower_emit(lowering, X86_FMOV, 8,
                 mir_memory(MIR_FRAME,
                            lowering->x86.vararg_area + SYSV_INTEGER_SAVE_SIZE + 16 * (int64_t)index),
                 mir_reg(slots->abi->float_registers[index]));
}

void x86_entry(Lowering *lowering) {
    const IrFunction *function = lowering->function;
    ArgumentSlots slots;
    uint32_t index;

    lowering->x86.abi = x86_abi(lowering->compiler, function->calling_convention);
    slots = first_slot(lowering->x86.abi);
    if (function->return_type != IR_VOID && aggregate(lowering, function->return_type) &&
        !place_result(lowering, lowering->x86.abi, function->return_type).part_count) {
        lowering->result_pointer = lower_new_reg(lowering, MIR_INT);
        x86_copy(lowering, lowering->result_pointer,
                 lowering->x86.abi->int_registers[slots.ints_used++]);
    }
    if (function->environment)
        x86_copy(lowering, lowering->local_registers[function->environment], R10);
    for (index = 0; index < function->parameters.length; index++) {
        const IrParameter *parameter = &function->parameters.data[index];
        ArgumentPlace place = place_argument(lowering, &slots, parameter->type);
        if (parameter->local) receive_parameter(lowering, parameter, &place);
    }
    if (function->flags & IR_FUNCTION_VARIADIC) save_variadic(lowering, &slots);
}

/* ---------------- call ---------------- */

/* A prepared argument: everything is computed before rsp moves. */
typedef struct {
    ArgumentPlace place;
    IrType type;      /* how it is passed */
    uint32_t value;   /* the value or the address of the structure */
    uint32_t part[2]; /* register arguments or the limbs of a wide scalar */
} Argument;

static void prepare_argument(Lowering *lowering, const IrArgument *source_argument,
                             ArgumentSlots *slots, Argument *prepared) {
    int part_index;
    uint32_t wide_bits;
    prepared->type = source_argument->valist ? IR_PTR : source_argument->type;
    prepared->place = place_argument(lowering, slots, prepared->type);
    wide_bits = wide_integer_bits(lowering->compiler, prepared->type);

    if (source_argument->valist &&
        slots->abi->positional) { /* there va_list is the pointer itself */
        prepared->value = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, X86_MOV, 8, mir_reg(prepared->value),
                 x86_address(lowering, source_argument->value));
    } else if (aggregate(lowering, prepared->type)) {
        uint64_t size = lowering->compiler->layouts[prepared->type].size;
        MirOperand source = mir_memory(x86_value(lowering, source_argument->value, IR_PTR), 0);
        if (prepared->place.indirect) { /* the callee gets its own copy */
            int64_t copy = mir_slot(lowering->machine, size ? size : 1, 16);
            x86_copy_block(lowering, mir_memory(MIR_FRAME, copy), source, size);
            prepared->value = x86_lea(lowering, mir_memory(MIR_FRAME, copy));
            prepared->part[0] = prepared->value;
            return;
        }
        prepared->value = source.reg;
        for (part_index = 0; part_index < prepared->place.part_count; part_index++)
            prepared->part[part_index] =
                load_part(lowering, source, &prepared->place.parts[part_index]);
        return;
    } else if (wide_bits) {
        WideReg value = wide_value(lowering, source_argument->value);
        if (prepared->place.indirect) {
            prepared->value = x86_lea(lowering, wide_temporary(lowering, value, wide_bits));
            prepared->part[0] = prepared->value;
        } else {
            prepared->part[0] = value.lo;
            prepared->part[1] = value.hi;
        }
        return;
    } else if (source_argument->extension != IR_EXTENSION_NONE || prepared->type == IR_I1) {
        prepared->value = x86_extended(lowering, source_argument->value, prepared->type,
                                       source_argument->extension == IR_EXTENSION_SEXT, 4);
    } else {
        prepared->value = x86_value(lowering, source_argument->value, prepared->type);
    }
    prepared->part[0] = prepared->value;
}

static void stack_argument(Lowering *lowering, const Argument *prepared) {
    MirOperand memory = mir_memory(RSP, (int64_t)prepared->place.offset);
    if (!prepared->place.indirect && wide_integer_bits(lowering->compiler, prepared->type)) {
        lower_emit(lowering, X86_MOV, 8, memory, mir_reg(prepared->part[0]));
        lower_emit(lowering, X86_MOV, 8, x86_at(memory, 8), mir_reg(prepared->part[1]));
    } else if (prepared->place.indirect || !aggregate(lowering, prepared->type)) {
        if (!prepared->place.indirect && ir_type_is_float(prepared->type))
            lower_emit(lowering, X86_FMOV, prepared->type == IR_F32 ? 4 : 8, memory,
                     mir_reg(prepared->value));
        else
            lower_emit(lowering, X86_MOV, 8, memory, mir_reg(prepared->value));
    } else {
        x86_copy_block(lowering, memory, mir_memory(prepared->value, 0),
                       lowering->compiler->layouts[prepared->type].size);
    }
}

/* Loads the arguments into registers and returns their mask. */
static uint64_t load_registers(Lowering *lowering, const Argument *arguments, uint32_t count,
                               const X86Abi *abi, bool variadic) {
    uint64_t used = 0;
    uint32_t index;
    int part_index;
    for (index = 0; index < count; index++)
        for (part_index = 0; part_index < arguments[index].place.part_count; part_index++) {
            uint32_t reg = arguments[index].place.parts[part_index].reg;
            x86_copy(lowering, reg, arguments[index].part[part_index]);
            used |= BIT64(reg);
            if (variadic && abi->positional &&
                reg >= MIR_FIRST_FLOAT) { /* Win64: into the integer register as well */
                uint32_t integer_twin = abi->int_registers[reg - MIR_FIRST_FLOAT];
                lower_emit(lowering, X86_MOVD, 8, mir_reg(integer_twin),
                         mir_reg(arguments[index].part[part_index]));
                used |= BIT64(integer_twin);
            }
        }
    return used;
}

void x86_emit_call(Lowering *lowering, MirOperand target, uint64_t uses, const X86Abi *abi) {
    MirOperand none = {0};
    MirInstruction *call = lower_emit(lowering, X86_CALL, 8, target, none);
    call->implicit_uses = uses;
    call->implicit_definitions = clobbered(abi);
}

static void adjust_stack(Lowering *lowering, int64_t bytes) {
    if (!bytes) return;
    if (bytes > 0 && lowering->compiler->windows && bytes >= X86_STACK_PAGE)
        x86_stack_allocate(lowering, x86_number(lowering, (uint64_t)bytes, 8));
    else
        lower_emit(lowering, bytes > 0 ? X86_SUB : X86_ADD, 8, mir_reg(RSP),
                 mir_immediate(bytes > 0 ? bytes : -bytes));
}

/* Copies the result from registers into new virtual ones and returns the slot. */
static void receive_aggregate(Lowering *lowering, const ArgumentPlace *result, int64_t slot) {
    uint32_t values[2];
    int part_index;
    for (part_index = 0; part_index < result->part_count; part_index++) {
        values[part_index] = lower_new_reg(
            lowering, result->parts[part_index].reg >= MIR_FIRST_FLOAT ? MIR_FLOAT : MIR_INT);
        x86_copy(lowering, values[part_index], result->parts[part_index].reg);
    }
    for (part_index = 0; part_index < result->part_count; part_index++)
        store_part(lowering, slot, &result->parts[part_index], values[part_index]);
}

void x86_call(Lowering *lowering, const IrInstruction *instruction) {
    const X86Abi *abi = x86_abi(lowering->compiler, instruction->mode);
    bool variadic = (instruction->flags & IR_FLAG_VARIADIC) != 0;
    bool has_aggregate = instruction->type != IR_VOID && aggregate(lowering, instruction->type);
    uint32_t callee = 0, environment = 0, result_address = 0, index;
    uint64_t used;
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    Argument *arguments = arena_alloc(&lowering->machine->arena,
                                      ((size_t)instruction->count + 1) * sizeof *arguments);
    ArgumentSlots slots = first_slot(abi);
    ArgumentPlace result;
    int64_t slot = 0, stack_bytes;

    memset(&result, 0, sizeof result);
    if (!symbol) callee = x86_value(lowering, instruction->first, IR_PTR);
    if (instruction->second) environment = x86_value(lowering, instruction->second, IR_PTR);
    if (has_aggregate) {
        result = place_result(lowering, abi, instruction->type);
        slot = aggregate_slot(lowering, instruction->type);
        if (!result.part_count) {
            result_address = x86_lea(lowering, mir_memory(MIR_FRAME, slot));
            slots.ints_used++;
        }
    }
    for (index = 0; index < instruction->count; index++)
        prepare_argument(lowering, &lowering->function->arguments.data[instruction->extra + index],
                         &slots, &arguments[index]);

    if (slots.stack_size > FRAME_LIMIT)
        compile_error(lowering->compiler, lowering->line, "the arguments are too large");
    stack_bytes = (int64_t)round_up(slots.stack_size, 16);
    adjust_stack(lowering, stack_bytes);
    for (index = 0; index < instruction->count; index++)
        if (!arguments[index].place.part_count) stack_argument(lowering, &arguments[index]);
    used = load_registers(lowering, arguments, instruction->count, abi, variadic);
    if (result_address) {
        x86_copy(lowering, abi->int_registers[0], result_address);
        used |= BIT64(abi->int_registers[0]);
    }
    if (variadic && !abi->positional) { /* al: number of vector registers used */
        lower_emit(lowering, X86_MOV, 4, mir_reg(RAX), mir_immediate(slots.floats_used));
        used |= BIT64(RAX);
    }
    if (environment) {
        x86_copy(lowering, R10, environment);
        used |= BIT64(R10);
    }
    /* env to an external function goes through the GOT: lazy PLT binding clobbers r10 */
    x86_emit_call(lowering,
                  symbol ? x86_symbol_target(lowering, symbol,
                                             environment && (symbol->flags & IR_SYMBOL_EXTERN))
                         : mir_reg(callee),
                  used, abi);
    adjust_stack(lowering, -stack_bytes);

    if (has_aggregate) {
        receive_aggregate(lowering, &result, slot);
        if (instruction->result)
            lower_emit(lowering, X86_LEA, 8, mir_reg(lowering->local_registers[instruction->result]),
                     mir_memory(MIR_FRAME, slot));
    } else if (instruction->result) {
        uint32_t destination = lowering->local_registers[instruction->result];
        if (wide_integer_bits(lowering->compiler, instruction->type)) {
            if (abi->positional) {
                MirOperand memory = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 16, 16));
                lower_emit(lowering, X86_MOVUPS, 16, memory, mir_reg(XMM0));
                load_wide(lowering, memory, destination);
            } else {
                wide_copy(lowering, wide_pair(destination), (WideReg){RAX, RDX});
            }
        } else {
            x86_copy(lowering, destination, is_register(instruction->type, RAX) ? RAX : XMM0);
        }
    }
}

/* memcpy, memmove, memset from the C library. */
void x86_call_libc(Lowering *lowering, const char *name, const uint32_t arguments[3]) {
    Compiler *compiler = lowering->compiler;
    const X86Abi *abi = x86_abi(compiler, IR_CONVENTION_C);
    const IrSymbol *imported = runtime_import(compiler, name);
    MirOperand target = imported ? x86_symbol_target(lowering, imported, false)
                                 : (MirOperand){.kind = MIR_SYMBOL, .symbol = asm_symbol_name(compiler, name),
                                                .relocation = compiler->windows ? MIR_DIRECT : MIR_PLT};
    uint64_t used = 0;
    int index;
    adjust_stack(lowering, abi->positional ? WIN64_HOME_SIZE : 0);
    for (index = 0; index < 3; index++) {
        x86_copy(lowering, abi->int_registers[index], arguments[index]);
        used |= BIT64(abi->int_registers[index]);
    }
    x86_emit_call(lowering, target, used, abi);
    adjust_stack(lowering, abi->positional ? -WIN64_HOME_SIZE : 0);
}

/* ---------------- return ---------------- */

void x86_return(Lowering *lowering, const IrInstruction *instruction) {
    IrType type = lowering->function->return_type;
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    uint64_t used = 0;
    MirInstruction *return_instruction;

    if (lowering->result_pointer != MIR_NO_REG) {
        x86_copy_block(lowering, mir_memory(lowering->result_pointer, 0),
                       mir_memory(x86_value(lowering, instruction->first, IR_PTR), 0),
                       lowering->compiler->layouts[type].size);
        x86_copy(lowering, RAX, lowering->result_pointer);
        used = BIT64(RAX);
    } else if (type != IR_VOID && aggregate(lowering, type)) {
        ArgumentPlace place = place_result(lowering, lowering->x86.abi, type);
        MirOperand source = mir_memory(x86_value(lowering, instruction->first, IR_PTR), 0);
        uint32_t values[2];
        int part_index;
        for (part_index = 0; part_index < place.part_count; part_index++)
            values[part_index] = load_part(lowering, source, &place.parts[part_index]);
        for (part_index = 0; part_index < place.part_count; part_index++) {
            x86_copy(lowering, place.parts[part_index].reg, values[part_index]);
            used |= BIT64(place.parts[part_index].reg);
        }
    } else if (wide_bits) {
        WideReg value = wide_value(lowering, instruction->first);
        if (lowering->x86.abi->positional) {
            lower_emit(lowering, X86_MOVUPS, 16, mir_reg(XMM0), wide_temporary(lowering, value, wide_bits));
            used = BIT64(XMM0);
        } else {
            wide_copy(lowering, (WideReg){RAX, RDX}, value);
            used = BIT64(RAX) | BIT64(RDX);
        }
    } else if (type != IR_VOID && instruction->first) {
        uint32_t reg = ir_type_is_float(type) ? XMM0 : RAX;
        uint32_t value =
            lowering->function->return_extension != IR_EXTENSION_NONE || type == IR_I1
                ? x86_extended(lowering, instruction->first, type,
                               lowering->function->return_extension == IR_EXTENSION_SEXT, 4)
                : x86_value(lowering, instruction->first, type);
        x86_copy(lowering, reg, value);
        used = BIT64(reg);
    }
    return_instruction = lower_emit0(lowering, X86_RET, 8);
    return_instruction->implicit_uses = used;
}

/* ---------------- variadic ---------------- */

static bool in_variadic(Lowering *lowering) {
    if (lowering->function->flags & IR_FUNCTION_VARIADIC) return true;
    compile_error(lowering->compiler, lowering->line, "vastart outside a variadic function");
    return false;
}

void x86_vastart(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand list = x86_address(lowering, instruction->first);
    if (!in_variadic(lowering)) return;
    if (lowering->x86.abi->positional) {
        uint32_t first =
            x86_lea(lowering, mir_memory(MIR_ARGUMENTS, 8 * (int64_t)lowering->x86.named_ints));
        lower_emit(lowering, X86_MOV, 8, list, mir_reg(first));
        return;
    }
    lower_emit(lowering, X86_MOV, 4, list, mir_immediate(8 * (int64_t)lowering->x86.named_ints));
    lower_emit(lowering, X86_MOV, 4, x86_at(list, 4),
             mir_immediate(SYSV_INTEGER_SAVE_SIZE + 16 * (int64_t)lowering->x86.named_floats));
    lower_emit(lowering, X86_MOV, 8, x86_at(list, 8),
             mir_reg(x86_lea(lowering, mir_memory(MIR_ARGUMENTS, (int64_t)lowering->x86.named_stack))));
    lower_emit(lowering, X86_MOV, 8, x86_at(list, 16),
             mir_reg(x86_lea(lowering, mir_memory(MIR_FRAME, lowering->x86.vararg_area))));
}

/* Takes the address from a pointer field and advances it to the next argument. */
static void take_pointer(Lowering *lowering, MirOperand field, uint32_t address) {
    lower_emit(lowering, X86_MOV, 8, mir_reg(address), field);
    lower_emit(lowering, X86_MOV, 8, field,
             mir_reg(lower_two_address(lowering, X86_ADD, 8, address, mir_immediate(8))));
}

/* Round the overflow cursor to the argument's alignment before advancing it. */
static void take_sysv_stack(Lowering *lowering, MirOperand list, IrType type, uint32_t address) {
    TypeLayout layout = lowering->compiler->layouts[type];
    uint32_t overflow = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, X86_MOV, 8, mir_reg(overflow), x86_at(list, 8));
    if (layout.align >= 16) {
        overflow = lower_two_address(lowering, X86_ADD, 8, overflow, mir_immediate(15));
        overflow = lower_two_address(lowering, X86_AND, 8, overflow, mir_immediate(~(int64_t)15));
    }
    x86_copy(lowering, address, overflow);
    lower_emit(lowering, X86_MOV, 8, x86_at(list, 8),
             mir_reg(lower_two_address(lowering, X86_ADD, 8, overflow,
                                mir_immediate((int64_t)round_up(layout.size, 8)))));
}

/* Wide integer arguments need two contiguous GP slots, or an aligned stack slot. */
static void next_sysv(Lowering *lowering, MirOperand list, IrType type, uint32_t address) {
    bool is_float = ir_type_is_float(type);
    uint64_t size = lowering->compiler->layouts[type].size;
    int64_t step = is_float ? 16 : (int64_t)round_up(size, 8);
    int64_t limit = is_float ? SYSV_SAVE_SIZE : SYSV_INTEGER_SAVE_SIZE;
    MirOperand offset_field = x86_at(list, is_float ? 4 : 0);
    uint32_t registers_block = lower_new_block(lowering), stack_block = lower_new_block(lowering),
             done_block = lower_new_block(lowering);
    uint32_t consumed = lower_new_reg(lowering, MIR_INT);

    lower_emit(lowering, X86_MOV, 4, mir_reg(consumed), offset_field);
    lower_emit(lowering, X86_CMP, 4, mir_reg(consumed), mir_immediate(limit - step));
    lower_flag_branch(lowering, COND_A, stack_block, registers_block);
    lowering->block = registers_block;
    lower_emit(lowering, X86_MOV, 8, mir_reg(address), x86_at(list, 16));
    lower_emit(lowering, X86_ADD, 8, mir_reg(address), mir_reg(consumed));
    lower_emit(lowering, X86_MOV, 4, offset_field,
             mir_reg(lower_two_address(lowering, X86_ADD, 4, consumed, mir_immediate(step))));
    lower_jump(lowering, done_block);
    lowering->block = stack_block;
    take_sysv_stack(lowering, list, type, address);
    lower_jump(lowering, done_block);
    lowering->block = done_block;
}

/* System V: a structure argument. Unlike a scalar, this may need BOTH
 * eightbytes from the save area at once (an int and a float eightbyte each
 * have their own, non-contiguous area there, so they are read separately
 * into a fresh frame slot rather than assumed adjacent) -- and, crucially,
 * either both fit or neither does: the psABI's own va_arg algorithm checks
 * every eightbyte the type needs before taking any of them, exactly the
 * same all-or-nothing rule classify/split already enforce for a named
 * struct argument above. gp_offset/fp_offset only ever grow by 8 bytes at a
 * time up to their fixed limits (next_sysv above relies on the same
 * invariant), so testing both unconditionally -- even when a type needs
 * none of one class -- is always harmless: the vacuous check can never
 * itself force the overflow path. */
static void next_sysv_aggregate(Lowering *lowering, MirOperand list, IrType type,
                                uint32_t address) {
    uint64_t size = lowering->compiler->layouts[type].size;
    uint8_t classes[2] = {NONE, NONE};
    bool from_memory = size > 16 || !classify(lowering, type, 0, classes);
    uint32_t ints_needed = from_memory ? 0 : (classes[0] == INTEGER) + (classes[1] == INTEGER);
    uint32_t floats_needed = from_memory ? 0 : (classes[0] == SSE) + (classes[1] == SSE);
    uint32_t check_floats_block = lower_new_block(lowering), registers_block = lower_new_block(lowering),
             stack_block = lower_new_block(lowering), done_block = lower_new_block(lowering);
    int64_t slot = aggregate_slot(lowering, type);
    uint32_t gp = 0, fp = 0, eightbyte;

    if (from_memory) {
        lower_jump(lowering, stack_block);
    } else {
        gp = lower_new_reg(lowering, MIR_INT);
        fp = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, X86_MOV, 4, mir_reg(gp), x86_at(list, 0));
        lower_emit(lowering, X86_MOV, 4, mir_reg(fp), x86_at(list, 4));
        lower_emit(lowering, X86_CMP, 4, mir_reg(gp),
                 mir_immediate(SYSV_INTEGER_SAVE_SIZE - 8 * (int64_t)ints_needed));
        lower_flag_branch(lowering, COND_A, stack_block, check_floats_block);
        lowering->block = check_floats_block;
        lower_emit(lowering, X86_CMP, 4, mir_reg(fp),
                 mir_immediate(SYSV_SAVE_SIZE - 16 * (int64_t)floats_needed));
        lower_flag_branch(lowering, COND_A, stack_block, registers_block);
    }

    lowering->block = registers_block;
    {
        uint32_t base = lower_new_reg(lowering, MIR_INT);
        uint32_t consumed_ints = 0, consumed_floats = 0;
        lower_emit(lowering, X86_MOV, 8, mir_reg(base), x86_at(list, 16));
        for (eightbyte = 0; eightbyte < 2; eightbyte++) {
            uint64_t part_size = size - 8 * eightbyte < 8 ? size - 8 * eightbyte : 8;
            uint32_t source;
            if (classes[eightbyte] == NONE) continue;
            if (classes[eightbyte] == INTEGER) {
                source = lower_two_address(lowering, X86_ADD, 8, base, mir_reg(gp));
                if (consumed_ints)
                    source = lower_two_address(lowering, X86_ADD, 8, source,
                                        mir_immediate(8 * (int64_t)consumed_ints));
                consumed_ints++;
                lower_emit(lowering, X86_MOV, 8, mir_memory(MIR_FRAME, slot + 8 * (int64_t)eightbyte),
                         mir_reg(x86_load_bytes(lowering, mir_memory(source, 0), part_size)));
            } else {
                uint32_t value = lower_new_reg(lowering, MIR_FLOAT);
                source = lower_two_address(lowering, X86_ADD, 8, base, mir_reg(fp));
                if (consumed_floats)
                    source = lower_two_address(lowering, X86_ADD, 8, source,
                                        mir_immediate(16 * (int64_t)consumed_floats));
                consumed_floats++;
                lower_emit(lowering, X86_FMOV, part_size > 4 ? 8 : 4, mir_reg(value),
                         mir_memory(source, 0));
                lower_emit(lowering, X86_FMOV, part_size > 4 ? 8 : 4,
                         mir_memory(MIR_FRAME, slot + 8 * (int64_t)eightbyte), mir_reg(value));
            }
        }
        if (ints_needed)
            lower_emit(lowering, X86_MOV, 4, x86_at(list, 0),
                     mir_reg(lower_two_address(lowering, X86_ADD, 4, gp,
                                        mir_immediate(8 * (int64_t)ints_needed))));
        if (floats_needed)
            lower_emit(lowering, X86_MOV, 4, x86_at(list, 4),
                     mir_reg(lower_two_address(lowering, X86_ADD, 4, fp,
                                        mir_immediate(16 * (int64_t)floats_needed))));
        lower_emit(lowering, X86_LEA, 8, mir_reg(address), mir_memory(MIR_FRAME, slot));
    }
    lower_jump(lowering, done_block);

    lowering->block = stack_block;
    take_sysv_stack(lowering, list, type, address);
    lower_jump(lowering, done_block);
    lowering->block = done_block;
}

void x86_vaarg(Lowering *lowering, const IrInstruction *instruction) {
    bool is_float = ir_type_is_float(instruction->type);
    MirOperand list = mir_memory(x86_value(lowering, instruction->first, IR_PTR), 0);
    uint32_t address = lower_new_reg(lowering, MIR_INT), result_register;

    if (instruction->type == IR_F32) {
        compile_error(lowering->compiler, lowering->line, "vaarg f32: read f64 and use fptrunc");
        return;
    }
    result_register = instruction->result ? lowering->local_registers[instruction->result]
                                          : lower_new_reg(lowering, is_float ? MIR_FLOAT : MIR_INT);
    if (aggregate(lowering, instruction->type)) {
        /* A structure value is always represented as a pointer to it (see
         * docs/IR.md), never raw bytes in a register, whatever its size. */
        if (lowering->x86.abi->positional) {
            uint64_t size = lowering->compiler->layouts[instruction->type].size;
            take_pointer(lowering, list, address);
            if (win_by_value(size)) /* the home slot already holds the bytes themselves */
                x86_copy(lowering, result_register, address);
            else /* the home slot holds a pointer to the caller's own copy */
                lower_emit(lowering, X86_MOV, 8, mir_reg(result_register), mir_memory(address, 0));
        } else {
            next_sysv_aggregate(lowering, list, instruction->type, result_register);
        }
        return;
    }
    if (lowering->x86.abi->positional)
        take_pointer(lowering, list, address);
    else
        next_sysv(lowering, list, instruction->type, address);

    if (wide_integer_bits(lowering->compiler, instruction->type)) {
        if (instruction->result) {
            if (lowering->x86.abi->positional) {
                uint32_t pointer = lower_new_reg(lowering, MIR_INT);
                lower_emit(lowering, X86_MOV, 8, mir_reg(pointer), mir_memory(address, 0));
                address = pointer;
            }
            load_wide(lowering, mir_memory(address, 0), result_register);
        }
    } else if (is_float)
        lower_emit(lowering, X86_FMOV, 8, mir_reg(result_register), mir_memory(address, 0));
    else
        x86_copy(lowering, result_register,
                 x86_load_bytes(lowering, mir_memory(address, 0),
                                lowering->compiler->layouts[instruction->type].size));
}
