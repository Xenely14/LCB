/* x86-32 calling conventions: cdecl (the default), stdcall, fastcall and
 * thiscall. Variadic functions use cdecl. Linux aggregate calls use cdecl.
 *
 * A float argument or return value is always on the stack or in ST(0) --
 * never a register, under any of the four conventions: fastcall/thiscall's
 * ECX/EDX are for a one-word integer or pointer. Stack arguments are packed
 * into consecutive words in declared order. Two-word integers return in
 * edx:eax. An indirect aggregate result uses a hidden stack argument that
 * the callee returns in eax. GNU Win32 thiscall passes it in ecx. SysV
 * cdecl leaves cleanup of the hidden stack argument to the callee. Named arguments
 * and results wider than two words use Clang's indirect _BitInt layout.
 * Wide variadic arguments occupy inline stack slots. */
#include "x86_32_lower.h"

static const uint8_t fastcall_registers[2] = {ECX, EDX};
static const uint8_t thiscall_registers[1] = {ECX};

static const X86_32Abi x86_32_cdecl = {NULL, 0, true};
static const X86_32Abi x86_32_stdcall = {NULL, 0, false};
static const X86_32Abi x86_32_fastcall = {fastcall_registers, 2, false};
static const X86_32Abi x86_32_thiscall = {thiscall_registers, 1, false};

static const X86_32Abi *calling_abi(int calling_convention, bool variadic) {
    if (variadic) return &x86_32_cdecl;
    switch (calling_convention) {
    case IR_CONVENTION_STDCALL: return &x86_32_stdcall;
    case IR_CONVENTION_FASTCALL: return &x86_32_fastcall;
    case IR_CONVENTION_THISCALL: return &x86_32_thiscall;
    default: return &x86_32_cdecl; /* c, fast: cdecl is the platform default here */
    }
}

/* GCC's i386 static chain register for the corresponding convention. */
static uint32_t environment_register(const X86_32Abi *abi) {
    return abi->int_register_count ? EAX : ECX;
}

static bool supported_type(Lowering *lowering, IrType type, const X86_32Abi *abi) {
    if (ir_type_is_aggregate(lowering->compiler->module, type)) {
        TypeLayout layout = lowering->compiler->layouts[type];
        bool windows = lowering->compiler->windows;
        uint64_t alignment_slack = windows ? (uint64_t)layout.align - 1 : 0;
        if (!windows && abi != &x86_32_cdecl) {
            compile_error(lowering->compiler, lowering->line,
                          "aggregate arguments and results require cdecl on x86-32");
            return false;
        }
        if ((!windows && layout.align > X86_32_STACK_ALIGNMENT) ||
            alignment_slack >= FRAME_LIMIT || layout.size > FRAME_LIMIT - alignment_slack) {
            compile_error(lowering->compiler, lowering->line,
                          "the aggregate is too large or too strictly aligned for the x86-32 ABI");
            return false;
        }
        return true;
    }
    return true;
}

static bool arguments_fit(Lowering *lowering, const X86_32Abi *abi, uint64_t size) {
    if (size <= FRAME_LIMIT && (abi->caller_cleans || size <= UINT16_MAX)) return true;
    compile_error(lowering->compiler, lowering->line, "the arguments are too large for the x86-32 ABI");
    return false;
}

static MirOperand aggregate_slot(Lowering *lowering, TypeLayout layout) {
    uint64_t size = layout.size ? layout.size : 1;
    if (lowering->compiler->windows && layout.align > 4) {
        /* A Win32 caller only guarantees four-byte stack alignment. */
        MirOperand storage = mir_memory(MIR_FRAME, mir_slot(lowering->machine, size + layout.align - 1, 4));
        uint32_t address = x86_32_lea(lowering, storage);
        address = x86_32_binary(lowering, X86_32_ADD, address, mir_immediate(layout.align - 1));
        address = x86_32_binary(lowering, X86_32_AND, address, mir_immediate(-(int64_t)layout.align));
        return mir_memory(address, 0);
    }
    return mir_memory(MIR_FRAME, mir_slot(lowering->machine, size, layout.align));
}

static bool indirect_argument(const Lowering *lowering, IrType type, bool named) {
    return lowering->compiler->target == IR_TARGET_X86_32_WINDOWS && named &&
           lowering->compiler->layouts[type].over_aligned;
}

/* Clang's GNU Win32 ABI checks the size of every member as well as the
 * outer type. MSVC only checks the total size. */
static uint32_t aggregate_return_bytes(const Lowering *lowering, IrType type) {
    const Compiler *compiler = lowering->compiler;
    TypeLayout layout = compiler->layouts[type];
    uint64_t size = layout.size;
    if (!compiler->windows || !size || size > 8 || (size & (size - 1))) return 0;
    if (compiler->target == IR_TARGET_X86_32_WINDOWS_GNU && layout.irregular_size) return 0;
    return (uint32_t)size;
}

/* GNU Win32 also returns a wrapped float or double in ST(0). */
static uint32_t return_float_bits(const Lowering *lowering, IrType type) {
    const Compiler *compiler = lowering->compiler;
    if (compiler->target == IR_TARGET_X86_32_WINDOWS_GNU && compiler->layouts[type].single_float)
        return (uint32_t)compiler->layouts[type].size * 8;
    return x86_32_float_bits(type);
}

static bool result_in_register(const Lowering *lowering, const X86_32Abi *abi) {
    return lowering->compiler->target == IR_TARGET_X86_32_WINDOWS_GNU && abi == &x86_32_thiscall;
}

static int64_t callee_cleanup(const Lowering *lowering, const X86_32Abi *abi,
                              uint32_t hidden_bytes, uint64_t stack_bytes) {
    if (!abi->caller_cleans) return (int64_t)stack_bytes;
    return lowering->compiler->windows ? 0 : hidden_bytes;
}

static void receive_aggregate(Lowering *lowering, uint32_t destination, MirOperand source, IrType type) {
    TypeLayout layout = lowering->compiler->layouts[type];
    /* A stack argument is already a by-value copy. Move it to a local slot
     * when the type requires more alignment than the argument area provides. */
    if (layout.align > 4) {
        MirOperand aligned = aggregate_slot(lowering, layout);
        x86_32_copy_memory(lowering, aligned, source, layout.size);
        source = aligned;
    }
    x86_32_emit(lowering, X86_32_LEA, mir_reg(destination), source);
}

/* GCC and Clang disagree on wide arguments while ECX or EDX is still
 * available. The stack layout agrees once the register slots are used. */
static bool pair_fits_stack(Lowering *lowering, const X86_32Abi *abi, uint32_t registers_used) {
    if (registers_used >= abi->int_register_count) return true;
    compile_error(lowering->compiler, lowering->line,
                  "on x86-32, register arguments must come before a two-word integer argument");
    return false;
}

static void load_pair(Lowering *lowering, IrOperand local, MirOperand source) {
    uint32_t low = x86_32_new_reg(lowering), high = x86_32_new_reg(lowering);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(low), source);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(high), x86_32_at(source, 4));
    x86_32_set_pair(lowering, local, low, high);
}

static WordRegs pair_value(Lowering *lowering, IrOperand operand, uint32_t bits) {
    WordRegs value = x86_32_wide_value(lowering, operand, bits);
    value.word[1] = x86_32_extend_reg(lowering, value.word[1], bits - 32, false);
    return value;
}

static TypeLayout large_integer_layout(const Lowering *lowering, uint32_t bits) {
    uint32_t alignment = lowering->compiler->windows ? 8 : 4;
    return (TypeLayout){.size = round_up((bits + 7) / 8, alignment), .align = alignment};
}

static void load_large_integer(Lowering *lowering, IrOperand local, MirOperand source, uint32_t bits) {
    x86_32_set_wide(lowering, local, x86_32_load_words(lowering, source, x86_32_word_count(bits)));
}

static void store_large_integer(Lowering *lowering, MirOperand destination, IrOperand source, uint32_t bits) {
    WordRegs value = x86_32_wide_value(lowering, source, bits);
    uint32_t count = (uint32_t)(large_integer_layout(lowering, bits).size / 4);
    x86_32_store_words(lowering, destination, value, bits, count);
}

void x86_32_entry(Lowering *lowering) {
    const IrFunction *function = lowering->function;
    IrType result_type = function->return_type;
    uint32_t index, int_used = 0;
    int64_t stack_offset = 0;

    lowering->x86.abi32 = calling_abi(function->calling_convention, function->flags & IR_FUNCTION_VARIADIC);
    if (function->environment)
        x86_32_copy(lowering, lowering->local_registers[function->environment],
                    environment_register(lowering->x86.abi32));
    if (!supported_type(lowering, result_type, lowering->x86.abi32)) return;
    if (wide_integer_bits(lowering->compiler, result_type) > 64 ||
        (ir_type_is_aggregate(lowering->compiler->module, result_type) &&
         !aggregate_return_bytes(lowering, result_type))) {
        MirOperand source = mir_memory(MIR_ARGUMENTS, 0);
        if (result_in_register(lowering, lowering->x86.abi32)) {
            source = mir_reg(ECX);
            int_used = 1;
        } else {
            stack_offset = 4;
        }
        lowering->result_pointer = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(lowering->result_pointer), source);
    }
    for (index = 0; index < function->parameters.length; index++) {
        const IrParameter *parameter = &function->parameters.data[index];
        uint32_t float_bits = x86_32_float_bits(parameter->type);
        uint32_t wide_bits = wide_integer_bits(lowering->compiler, parameter->type);
        uint32_t destination;
        MirOperand source;
        if (!supported_type(lowering, parameter->type, lowering->x86.abi32)) return;
        if (ir_type_is_aggregate(lowering->compiler->module, parameter->type) &&
            !indirect_argument(lowering, parameter->type, true)) {
            if (parameter->local)
                receive_aggregate(lowering, lowering->local_registers[parameter->local],
                                  mir_memory(MIR_ARGUMENTS, stack_offset), parameter->type);
            stack_offset += (int64_t)round_up(lowering->compiler->layouts[parameter->type].size, 4);
            continue;
        }
        if (float_bits) { /* always on the stack, whatever the convention */
            source = mir_memory(MIR_ARGUMENTS, stack_offset);
            stack_offset += float_bits / 8;
            if (parameter->local)
                x86_32_float_copy(lowering,
                                  mir_memory(MIR_FRAME, lowering->x86.local_slots[parameter->local]),
                                  source, float_bits);
            continue;
        }
        if (wide_bits && wide_bits <= 64) {
            if (!pair_fits_stack(lowering, lowering->x86.abi32, int_used)) return;
            if (parameter->local)
                load_pair(lowering, parameter->local, mir_memory(MIR_ARGUMENTS, stack_offset));
            stack_offset += 8;
            continue;
        }
        if (int_used < lowering->x86.abi32->int_register_count) {
            source = mir_reg(lowering->x86.abi32->int_registers[int_used++]);
        } else {
            source = mir_memory(MIR_ARGUMENTS, stack_offset);
            stack_offset += 4;
        }
        if (!parameter->local) continue;
        destination = lowering->local_registers[parameter->local];
        if (source.kind == MIR_REG)
            x86_32_copy(lowering, destination, source.reg);
        else
            x86_32_emit(lowering, X86_32_MOV, mir_reg(destination), source);
        if (wide_bits > 64)
            load_large_integer(lowering, parameter->local, mir_memory(destination, 0), wide_bits);
        if (parameter->valist) {
            MirOperand list = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 4, 4));
            x86_32_emit(lowering, X86_32_MOV, list, mir_reg(destination));
            x86_32_emit(lowering, X86_32_LEA, mir_reg(destination), list);
        }
    }
    if (!arguments_fit(lowering, lowering->x86.abi32, (uint64_t)stack_offset)) return;
    lowering->x86.stack_bytes = (uint32_t)stack_offset;
}

/* Prepare values and source addresses before filling the outgoing area. */
typedef struct {
    uint32_t value, high; /* integer/pointer value, with high for a pair */
    MirOperand address;   /* source of a float or aggregate copy */
    uint32_t size;        /* exact size of a memory copy */
    uint32_t stack_size;
    uint32_t reg;
} Argument;

static void prepare_argument(Lowering *lowering, const IrArgument *source, const X86_32Abi *abi,
                             bool named, uint32_t *int_used, Argument *prepared) {
    IrType type = source->valist ? IR_PTR : source->type;
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    uint32_t float_bits = x86_32_float_bits(type);
    if (!supported_type(lowering, type, abi)) return;
    if (ir_type_is_aggregate(lowering->compiler->module, type)) {
        TypeLayout layout = lowering->compiler->layouts[type];
        MirOperand address = x86_32_address(lowering, source->value);
        if (!indirect_argument(lowering, type, named)) {
            prepared->address = address;
            prepared->size = (uint32_t)layout.size;
            prepared->stack_size = (uint32_t)round_up(layout.size, 4);
            return;
        }
        MirOperand copy = aggregate_slot(lowering, layout);
        x86_32_copy_memory(lowering, copy, address, layout.size);
        prepared->value = x86_32_lea(lowering, copy);
    } else if (float_bits) {
        prepared->address = x86_32_float_address(lowering, source->value, type);
        prepared->size = prepared->stack_size = float_bits / 8;
        return;
    } else if (wide_bits > 64) {
        TypeLayout layout = large_integer_layout(lowering, wide_bits);
        MirOperand copy = aggregate_slot(lowering, layout);
        store_large_integer(lowering, copy, source->value, wide_bits);
        if (!named) {
            prepared->address = copy;
            prepared->size = prepared->stack_size = (uint32_t)layout.size;
            return;
        }
        prepared->value = x86_32_lea(lowering, copy);
    } else if (wide_bits) {
        WordRegs value;
        if (!pair_fits_stack(lowering, abi, *int_used)) return;
        value = pair_value(lowering, source->value, wide_bits);
        prepared->value = value.word[0];
        prepared->high = value.word[1];
        prepared->stack_size = 8;
        return;
    } else if (source->valist) {
        prepared->value = x86_32_new_reg(lowering);
        x86_32_emit(lowering, X86_32_MOV, mir_reg(prepared->value),
                    x86_32_address(lowering, source->value));
    } else {
        prepared->value = source->extension != IR_EXTENSION_NONE
                              ? x86_32_extended(lowering, source->value, type,
                                                source->extension == IR_EXTENSION_SEXT)
                              : x86_32_value(lowering, source->value, type);
    }
    if (*int_used < abi->int_register_count)
        prepared->reg = abi->int_registers[(*int_used)++];
    else
        prepared->stack_size = 4;
}

/* Caller-saved: a call may clobber these even when it never names them. */
#define X86_32_VOLATILE (BIT(EAX) | BIT(ECX) | BIT(EDX))

static void emit_call(Lowering *lowering, MirOperand target, uint32_t used) {
    MirOperand none = {0};
    MirInstruction *call = x86_32_emit(lowering, X86_32_CALL, target, none);
    call->implicit_uses = used;
    call->implicit_definitions = X86_32_VOLATILE;
}

void x86_32_call_words(Lowering *lowering, const char *name, const uint32_t *arguments, uint32_t count) {
    const IrSymbol *imported = runtime_import(lowering->compiler, name);
    MirOperand target = imported ? x86_32_symbol_target(lowering, imported)
                                 : x86_32_external_target(lowering, name);
    int64_t reservation = (int64_t)round_up((uint64_t)count * 4, X86_32_STACK_ALIGNMENT);
    uint32_t index;
    x86_32_stack_adjust(lowering, reservation);
    for (index = 0; index < count; index++)
        x86_32_emit(lowering, X86_32_MOV, mir_memory(ESP, index * 4), mir_reg(arguments[index]));
    emit_call(lowering, target, 0);
    x86_32_stack_adjust(lowering, -reservation);
}

void x86_32_call(Lowering *lowering, const IrInstruction *instruction) {
    bool variadic = (instruction->flags & IR_FLAG_VARIADIC) != 0;
    const X86_32Abi *abi = calling_abi(instruction->mode, variadic);
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    Argument *arguments =
        arena_alloc(&lowering->machine->arena, (size_t)instruction->count * sizeof *arguments);
    uint32_t callee = 0, environment = 0, index, used_mask = 0, result_pointer = 0;
    IrType type = instruction->type;
    uint32_t result_float_bits = return_float_bits(lowering, type);
    uint32_t result_wide_bits = wide_integer_bits(lowering->compiler, type);
    bool aggregate = ir_type_is_aggregate(lowering->compiler->module, type);
    uint32_t register_bytes = aggregate ? aggregate_return_bytes(lowering, type) : 0;
    bool indirect_result = (aggregate && !register_bytes) || result_wide_bits > 64;
    bool register_result = indirect_result && result_in_register(lowering, abi);
    uint32_t int_used = register_result ? 1 : 0;
    uint32_t hidden_bytes = indirect_result && !register_result ? 4 : 0;
    uint64_t stack_bytes = hidden_bytes;
    int64_t stack_offset, reservation;
    MirOperand result = {0}, none = {0};

    if (!supported_type(lowering, type, abi)) return;
    if (result_wide_bits > 64)
        result = aggregate_slot(lowering, large_integer_layout(lowering, result_wide_bits));
    else if (aggregate && (indirect_result || instruction->result))
        result = aggregate_slot(lowering, lowering->compiler->layouts[type]);
    if (indirect_result) result_pointer = x86_32_lea(lowering, result);
    if (!symbol) callee = x86_32_value(lowering, instruction->first, IR_PTR);
    if (instruction->second) environment = x86_32_value(lowering, instruction->second, IR_PTR);
    for (index = 0; index < instruction->count; index++) {
        prepare_argument(lowering, &lowering->function->arguments.data[instruction->extra + index],
                         abi, !variadic || index < instruction->third, &int_used, &arguments[index]);
        stack_bytes += arguments[index].stack_size;
    }
    if (lowering->compiler->failed || !arguments_fit(lowering, abi, stack_bytes)) return;

    reservation = (int64_t)round_up(stack_bytes, X86_32_STACK_ALIGNMENT);
    x86_32_stack_adjust(lowering, reservation);
    stack_offset = hidden_bytes;
    if (hidden_bytes)
        x86_32_emit(lowering, X86_32_MOV, mir_memory(ESP, 0), mir_reg(result_pointer));
    for (index = 0; index < instruction->count; index++)
        if (arguments[index].stack_size) {
            MirOperand destination = mir_memory(ESP, stack_offset);
            if (arguments[index].size) {
                x86_32_copy_memory(lowering, destination, arguments[index].address, arguments[index].size);
            } else {
                x86_32_emit(lowering, X86_32_MOV, destination, mir_reg(arguments[index].value));
                if (arguments[index].stack_size == 8)
                    x86_32_emit(lowering, X86_32_MOV, x86_32_at(destination, 4),
                                mir_reg(arguments[index].high));
            }
            stack_offset += arguments[index].stack_size;
        }
    for (index = 0; index < instruction->count; index++)
        if (arguments[index].reg) {
            x86_32_copy(lowering, arguments[index].reg, arguments[index].value);
            used_mask |= BIT(arguments[index].reg);
        }
    if (register_result) {
        x86_32_copy(lowering, ECX, result_pointer);
        used_mask |= BIT(ECX);
    }
    if (environment) {
        uint32_t reg = environment_register(abi);
        x86_32_copy(lowering, reg, environment);
        used_mask |= BIT(reg);
    }

    emit_call(lowering, symbol ? x86_32_symbol_target(lowering, symbol) : mir_reg(callee), used_mask);
    stack_offset = callee_cleanup(lowering, abi, hidden_bytes, stack_bytes);
    x86_32_stack_adjust(lowering, stack_offset - reservation);

    if (!instruction->result) {
        if (result_float_bits) x86_32_emit0(lowering, X86_32_FSTP0);
        return;
    }
    if (result_float_bits) {
        if (!aggregate) result = mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]);
        x86_32_emit(lowering, result_float_bits == 32 ? X86_32_FSTPS : X86_32_FSTPL, result, none);
        if (!aggregate) return;
    } else if (register_bytes) {
        int move = register_bytes == 1 ? X86_32_MOVB : register_bytes == 2 ? X86_32_MOVW : X86_32_MOV;
        x86_32_emit(lowering, move, result, mir_reg(EAX));
        if (register_bytes == 8)
            x86_32_emit(lowering, X86_32_MOV, x86_32_at(result, 4), mir_reg(EDX));
    }
    if (aggregate) {
        x86_32_emit(lowering, X86_32_LEA, mir_reg(lowering->local_registers[instruction->result]), result);
    } else if (result_wide_bits) {
        if (result_wide_bits > 64)
            load_large_integer(lowering, instruction->result, result, result_wide_bits);
        else
            x86_32_set_pair(lowering, instruction->result, EAX, EDX);
    } else {
        x86_32_copy(lowering, lowering->local_registers[instruction->result], EAX);
    }
}

void x86_32_return(Lowering *lowering, const IrInstruction *instruction) {
    /* ret carries no type of its own (see ir_opcodes: its syntax is just
     * "?", an optional value) -- the type to read instruction->first as is
     * the function's own declared return type. */
    IrType type = lowering->function->return_type;
    int64_t pop_bytes = callee_cleanup(lowering, lowering->x86.abi32, lowering->result_pointer != MIR_NO_REG ? 4 : 0,
                                       lowering->x86.stack_bytes);
    MirOperand none = {0};
    uint32_t used = 0;
    if (instruction->first) {
        uint32_t float_bits = return_float_bits(lowering, type);
        uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
        if (lowering->result_pointer != MIR_NO_REG) {
            MirOperand destination = mir_memory(lowering->result_pointer, 0);
            if (wide_bits > 64) {
                store_large_integer(lowering, destination, instruction->first, wide_bits);
            } else {
                MirOperand source = x86_32_address(lowering, instruction->first);
                x86_32_copy_memory(lowering, destination, source, lowering->compiler->layouts[type].size);
            }
            x86_32_copy(lowering, EAX, lowering->result_pointer);
            used = BIT(EAX);
        } else if (float_bits) {
            MirOperand source = ir_type_is_float(type) ? x86_32_float_address(lowering, instruction->first, type)
                                                       : x86_32_address(lowering, instruction->first);
            x86_32_emit(lowering, float_bits == 32 ? X86_32_FLDS : X86_32_FLDL, source, none);
        } else if (ir_type_is_aggregate(lowering->compiler->module, type)) {
            uint32_t size = aggregate_return_bytes(lowering, type);
            int move = size == 1 ? X86_32_MOVZX8 : size == 2 ? X86_32_MOVZX16 : X86_32_MOV;
            MirOperand source = x86_32_address(lowering, instruction->first);
            x86_32_emit(lowering, move, mir_reg(EAX), source);
            used = BIT(EAX);
            if (size == 8) {
                x86_32_emit(lowering, X86_32_MOV, mir_reg(EDX), x86_32_at(source, 4));
                used |= BIT(EDX);
            }
        } else {
            if (wide_bits) {
                WordRegs value = pair_value(lowering, instruction->first, wide_bits);
                x86_32_copy(lowering, EAX, value.word[0]);
                x86_32_copy(lowering, EDX, value.word[1]);
                used = BIT(EAX) | BIT(EDX);
            } else {
                x86_32_copy(lowering, EAX, x86_32_value(lowering, instruction->first, type));
                used = BIT(EAX);
            }
        }
    }
    x86_32_emit(lowering, X86_32_RET, mir_immediate(pop_bytes), none)->implicit_uses = used;
}

/* The i386 va_list stores a pointer to the next stack argument. */
void x86_32_vastart(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand list = x86_32_address(lowering, instruction->first);
    MirOperand first = mir_memory(MIR_ARGUMENTS, lowering->x86.stack_bytes);
    x86_32_emit(lowering, X86_32_MOV, list, mir_reg(x86_32_lea(lowering, first)));
}

void x86_32_vaarg(Lowering *lowering, const IrInstruction *instruction) {
    IrType type = instruction->type;
    uint32_t float_bits = x86_32_float_bits(type);
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    MirOperand list, source;
    uint32_t cursor, next;
    int64_t size;

    if (!supported_type(lowering, type, &x86_32_cdecl)) return;
    list = x86_32_address(lowering, instruction->first);
    cursor = x86_32_new_reg(lowering);
    size = wide_bits > 64 ? (int64_t)large_integer_layout(lowering, wide_bits).size
                          : (int64_t)round_up(lowering->compiler->layouts[type].size, 4);
    x86_32_emit(lowering, X86_32_MOV, mir_reg(cursor), list);
    next = x86_32_binary(lowering, X86_32_ADD, cursor, mir_immediate(size));
    x86_32_emit(lowering, X86_32_MOV, list, mir_reg(next));

    if (!instruction->result) return;
    source = mir_memory(cursor, 0);
    if (ir_type_is_aggregate(lowering->compiler->module, type)) {
        receive_aggregate(lowering, lowering->local_registers[instruction->result], source, type);
    } else if (float_bits) {
        MirOperand destination = mir_memory(MIR_FRAME, lowering->x86.local_slots[instruction->result]);
        x86_32_float_copy(lowering, destination, source, float_bits);
    } else if (wide_bits > 64) {
        load_large_integer(lowering, instruction->result, source, wide_bits);
    } else if (wide_bits) {
        load_pair(lowering, instruction->result, source);
    } else {
        x86_32_emit(lowering, X86_32_MOV, mir_reg(lowering->local_registers[instruction->result]),
                    source);
    }
}
