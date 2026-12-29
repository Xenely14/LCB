/* AAPCS64. Homogeneous aggregates of 1..4 floats use consecutive
 * SIMD registers if available, even when larger than 16 bytes. Other
 * aggregates use at most two integer slots or pass indirectly. An
 * indirect result uses x8 and leaves x0 available for arguments.
 *
 * Darwin stacks unnamed arguments. Windows variadic calls use the
 * integer convention throughout. Both reserve x18, so closures use
 * x9 there and x18 on the other targets. */
#include <string.h>

#include "arm64_lower.h"

static bool aggregate(const Lowering *lowering, IrType type) {
    return ir_type_is_aggregate(lowering->compiler->module, type);
}

void arm64_emit_call(Lowering *lowering, MirOperand target, uint64_t uses) {
    MirOperand none = {0};
    MirInstruction *call = lower_emit(lowering, target.kind == MIR_SYMBOL ? ARM64_BL : ARM64_BLR, 8,
                                      target, none);
    call->implicit_uses = uses;
    call->implicit_definitions = ~ARM64_CALLEE_SAVED & ~(MIR_BIT(SP) | MIR_BIT(FP) | MIR_BIT(LR));
}

/* ---------------- structures ---------------- */

enum { HFA_MAX = 4 };

typedef struct {
    bool is_float;        /* registers come from the v bank, not x */
    bool indirect;        /* the value transferred is a pointer to a copy, not the structure itself */
    bool stack;           /* doesn't fit in registers: goes on the stack instead */
    uint32_t count;       /* registers used: 1-2 int, 1-4 float */
    uint32_t first_reg;   /* X0+.. or V0+..; meaningless when stack is true */
    uint32_t member_size; /* HFA member width, 4 or 8; meaningless when !is_float */
    uint32_t alignment;   /* alignment of the passed value, after any indirect conversion */
    uint64_t stack_size;  /* size of the value including ABI rounding */
} Place;

typedef struct {
    IrType element;
    uint32_t count;
} HomogeneousFloats;

/* Find the addressable members after layout. Union alternatives share
 * storage, so take their maximum extent. Padding disqualifies an HFA. */
static HomogeneousFloats homogeneous_floats(const Lowering *lowering, IrType type) {
    const IrTypeInfo *type_info = &lowering->compiler->module->types.data[type];
    const TypeLayout *layouts = lowering->compiler->layouts;
    HomogeneousFloats shape = {0}, none = {0};
    uint32_t index;

    if (ir_type_is_float(type)) return (HomogeneousFloats){type, 1};
    if (type_info->kind == IR_KIND_ARRAY) {
        shape = homogeneous_floats(lowering, type_info->element);
        if (!shape.count || type_info->count > HFA_MAX / shape.count) return none;
        shape.count *= (uint32_t)type_info->count;
    } else if (type_info->kind == IR_KIND_STRUCT || type_info->kind == IR_KIND_UNION) {
        for (index = 0; index < type_info->field_count; index++) {
            IrType field = type_info->fields[index];
            HomogeneousFloats member;
            if (!layouts[field].size) continue;
            member = homogeneous_floats(lowering, field);
            if (!member.count || (shape.count && shape.element != member.element)) return none;
            shape.element = member.element;
            if (type_info->kind == IR_KIND_STRUCT) shape.count += member.count;
            else if (member.count > shape.count) shape.count = member.count;
            if (shape.count > HFA_MAX) return none;
        }
    }
    return shape.count && layouts[type].size == shape.count * layouts[shape.element].size ? shape : none;
}

/* AAPCS64 uses the members' alignment before adjustment of the whole
 * composite. Its argument copies are aligned to either 8 or 16 bytes. */
static uint32_t argument_alignment(const Lowering *lowering, IrType type) {
    const IrTypeInfo *type_info = &lowering->compiler->module->types.data[type];
    const TypeLayout *layouts = lowering->compiler->layouts;
    uint32_t index;
    if (type_info->kind != IR_KIND_STRUCT && type_info->kind != IR_KIND_UNION)
        return layouts[type].align > 8 ? 16 : 8;
    if (!type_info->packed)
        for (index = 0; index < type_info->field_count; index++)
            if (layouts[type_info->fields[index]].align > 8) return 16;
    return 8;
}

/* Register group and stack layout of a composite or 128-bit integer, shared
 * by call placement and vaarg. */
static void aggregate_shape(const Lowering *lowering, IrType type, Place *place, bool integer_only) {
    uint64_t size = lowering->compiler->layouts[type].size;
    HomogeneousFloats hfa = integer_only ? (HomogeneousFloats){0} : homogeneous_floats(lowering, type);

    memset(place, 0, sizeof *place);
    place->alignment = argument_alignment(lowering, type);
    place->stack_size = round_up(size, 8);
    if (hfa.count) {
        place->is_float = true;
        place->member_size = hfa.element == IR_F32 ? 4 : 8;
        place->count = hfa.count;
        return;
    }
    place->indirect = size > 16;
    if (place->indirect) {
        place->alignment = 8;
        place->stack_size = 8;
    }
    place->count = (uint32_t)(place->stack_size / 8);
}

/* Where a composite or wide integer argument, parameter or result goes
 * next, advancing *ints_used and *floats_used the way AAPCS64's NGRN/NSRN
 * do: once a class's count would exceed 8, it is pinned at 8 and everything
 * of that class from here on also goes to the stack, since the counters
 * only ever grow. A return value is classified the same way, starting from
 * a pair of counters that are always zero, as AAPCS64 itself says (6.9). */
static Place place_aggregate(const Lowering *lowering, IrType type, uint32_t *ints_used,
                             uint32_t *floats_used, bool integer_only) {
    Place place;
    aggregate_shape(lowering, type, &place, integer_only);
    if (place.is_float) {
        if (*floats_used + place.count <= ARM64_FLOAT_ARGS) {
            place.first_reg = V0 + *floats_used;
            *floats_used += place.count;
        } else {
            *floats_used = ARM64_FLOAT_ARGS;
            place.stack = true;
        }
        return place;
    }
    if (!lowering->compiler->macos && place.alignment == 16 && place.count)
        *ints_used = (*ints_used + 1) & ~1u;
    if (*ints_used + place.count <= ARM64_INT_ARGS) {
        place.first_reg = X0 + *ints_used;
        *ints_used += place.count;
    } else {
        *ints_used = ARM64_INT_ARGS;
        place.stack = true;
    }
    return place;
}

static Place place_argument(const Lowering *lowering, IrType type, uint32_t *ints_used,
                            uint32_t *floats_used, bool unnamed, bool integer_only) {
    bool composite = aggregate(lowering, type) || wide_integer_bits(lowering->compiler, type);
    Place place = {.stack = true};
    if (composite) {
        if (unnamed) {
            aggregate_shape(lowering, type, &place, false);
            place.stack = true;
        } else {
            place = place_aggregate(lowering, type, ints_used, floats_used, integer_only);
        }
    } else {
        uint32_t *used;
        bool float_registers;
        place.is_float = ir_type_is_float(type);
        float_registers = place.is_float && !integer_only;
        place.alignment = 8;
        place.stack_size = 8;
        used = float_registers ? floats_used : ints_used;
        if (!unnamed && *used < (float_registers ? ARM64_FLOAT_ARGS : ARM64_INT_ARGS)) {
            place.first_reg = (float_registers ? V0 : X0) + (*used)++;
            place.stack = false;
        }
    }
    if (place.stack && lowering->compiler->macos && !place.indirect) {
        TypeLayout layout = lowering->compiler->layouts[type];
        /* Darwin coerces a named non-HFA composite to one or two integer words. */
        bool compact = !unnamed && (!composite || place.is_float);
        place.alignment = !compact && layout.align < 8 ? 8 : layout.align;
        place.stack_size = compact ? layout.size : round_up(layout.size, 8);
    }
    return place;
}

static bool darwin_unnamed(const Lowering *lowering, const IrInstruction *call, uint32_t index) {
    return lowering->compiler->macos && (call->flags & IR_FLAG_VARIADIC) && index >= call->third;
}

static uint32_t environment_register(const Lowering *lowering) {
    return lowering->compiler->macos || lowering->compiler->windows ? X9 : X18;
}

static bool is_indirect_aggregate(const Lowering *lowering, IrType type, bool integer_only) {
    Place place;
    aggregate_shape(lowering, type, &place, integer_only);
    return place.indirect;
}

static uint64_t next_stack_place(const Place *place, uint64_t *offset) {
    uint64_t start = round_up(*offset, place->alignment);
    *offset = start + place->stack_size;
    return start;
}

static WideReg load_wide_argument(Lowering *lowering, uint32_t base, int64_t offset) {
    WideReg result = {lower_new_reg(lowering, MIR_INT), lower_new_reg(lowering, MIR_INT)};
    lower_emit(lowering, ARM64_LDR, 8, mir_reg(result.lo), mir_memory(base, offset));
    lower_emit(lowering, ARM64_LDR, 8, mir_reg(result.hi), mir_memory(base, offset + 8));
    return result;
}

/* Reads up to 8 bytes starting at address+offset into one register without
 * reading past them: the largest aligned power-of-two piece, combined with
 * a shifted read of the rest. Needed because a structure's own size is
 * rarely a clean power of two, and its own memory (unlike a frame slot this
 * file allocates itself, always rounded up) is never padded past its true
 * size. */
static uint32_t load_bytes(Lowering *lowering, uint32_t address, uint64_t offset, uint64_t size) {
    uint64_t piece = size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
    uint32_t piece_address = offset ? lower_binary_reg(lowering, ARM64_ADD, 8, address,
                                                   arm64_number(lowering, offset))
                                   : address;
    uint32_t result = arm64_load(lowering, piece_address, piece, MIR_INT);
    uint32_t high;
    if (piece == size) return result;
    high = load_bytes(lowering, address, offset + piece, size - piece);
    high = lower_immediate(lowering, ARM64_LSL, 8, high, piece * 8);
    return lower_binary_reg(lowering, ARM64_ORR, 8, high, result);
}

static void store_stack_bytes(Lowering *lowering, uint64_t offset, uint64_t size, uint32_t value) {
    while (size) {
        unsigned width = size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
        int opcode = width == 1 ? ARM64_STRB : width == 2 ? ARM64_STRH : ARM64_STR;
        lower_emit(lowering, opcode, width == 8 ? 8 : 4, mir_memory(SP, (int64_t)offset), mir_reg(value));
        size -= width;
        if (size) value = lower_immediate(lowering, ARM64_LSR, 8, value, width * 8);
        offset += width;
    }
}

/* Reads place->count registers' worth of a structure's bytes starting at
 * `address` (its own total size `size`): a flat byte copy for a plain
 * composite, "as though loaded by a sequence of LDR instructions" (C.12),
 * or that many consecutive HFA leaf members, which (being a whole number of
 * 4- or 8-byte pieces by construction) never need load_bytes's precision. */
static void load_place(Lowering *lowering, const Place *place, uint32_t address, uint64_t size,
                       uint32_t *values) {
    uint64_t offset = 0, remaining = size;
    uint32_t index;
    for (index = 0; index < place->count; index++) {
        if (place->is_float) {
            uint32_t chunk_address = offset ? lower_binary_reg(lowering, ARM64_ADD, 8, address,
                                                          arm64_number(lowering, offset))
                                            : address;
            values[index] = arm64_load(lowering, chunk_address, place->member_size, MIR_FLOAT);
            offset += place->member_size;
        } else {
            uint64_t chunk = remaining < 8 ? remaining : 8;
            values[index] = load_bytes(lowering, address, offset, chunk);
            offset += 8;
            remaining -= chunk;
        }
    }
}

/* A fresh frame slot big enough to hold a copy of this type's bytes,
 * rounded up to a whole number of 8-byte registers so store_place below
 * never writes past the allocation, even for a size that isn't itself a
 * multiple of 8. Returns the MIR_FRAME offset. */
static int64_t frame_slot(Lowering *lowering, IrType type) {
    TypeLayout layout = lowering->compiler->layouts[type];
    return mir_slot(lowering->machine, layout.size ? round_up(layout.size, 8) : 8, layout.align);
}

/* Materialize a frame slot address as a value. */
static uint32_t frame_address(Lowering *lowering, int64_t slot) {
    uint32_t address = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_LEA, 8, mir_reg(address), mir_memory(MIR_FRAME, slot));
    return address;
}

/* The reverse of load_place, into a frame slot of this file's own making
 * (see frame_slot and frame_address): always a whole register's worth per
 * chunk, since the destination is already rounded up, so no byte-precision
 * is needed here. */
static void store_place(Lowering *lowering, const Place *place, uint32_t address,
                        const uint32_t *values) {
    uint64_t offset = 0;
    uint32_t index;
    for (index = 0; index < place->count; index++) {
        int width = place->is_float ? (int)place->member_size : 8;
        uint32_t chunk_address = offset ? lower_binary_reg(lowering, ARM64_ADD, 8, address,
                                                       arm64_number(lowering, offset))
                                        : address;
        arm64_store(lowering, chunk_address, values[index], (uint64_t)width);
        offset += (uint64_t)width;
    }
}

/* Copies a >16-byte structure argument into a fresh frame slot of its own
 * (AAPCS64 requires the caller to make an independent copy, 6.8.2 rule B.4)
 * and returns that copy's address: the pointer actually passed. */
static uint32_t copy_aggregate(Lowering *lowering, IrType type, uint32_t source) {
    TypeLayout layout = lowering->compiler->layouts[type];
    int64_t slot = mir_slot(lowering->machine, layout.size ? layout.size : 1, layout.align);
    uint32_t destination = lower_new_reg(lowering, MIR_INT);
    uint32_t arguments[3];
    lower_emit(lowering, ARM64_LEA, 8, mir_reg(destination), mir_memory(MIR_FRAME, slot));
    arguments[0] = destination;
    arguments[1] = source;
    arguments[2] = arm64_number(lowering, layout.size);
    arm64_call_libc(lowering, "memcpy", arguments);
    return destination;
}

/* ---------------- variadic ---------------- */

/* AAPCS64's own va_list is a 5-field struct (unlike Windows x86-64 or
 * riscv64's bare pointer): stack, gr_top, vr_top, gr_offs, vr_offs, at byte
 * offsets 0/8/16/24/28 (IR_KIND_VALIST's size and align, layout.c). gr_top/
 * vr_top each point one past their own register-save area, and gr_offs/
 * vr_offs are negative byte counts back from there to the first UNNAMED
 * register; reading one just walks the offset up toward 0 -- the same
 * shape x86-64 SysV's own 4-field va_list already uses here (x86_call.c).
 * Confirmed against aarch64-gcc's own va_start expansion (field offsets,
 * save-area placement, the exact gr_offs/vr_offs formulas below) before any
 * of this was written. Unlike gcc, every one of the 8 integer and 8 float
 * argument registers is saved here, even the ones a named parameter already
 * consumed: a few wasted bytes for a save loop with no special cases,
 * harmless since nothing outside this backend's own vastart/vaarg ever
 * reads these fields. */
enum { ARM64_VA_GP_SIZE = 8 * ARM64_INT_ARGS, ARM64_VA_FP_SIZE = 16 * ARM64_FLOAT_ARGS };

static void save_variadic(Lowering *lowering, uint32_t ints_used, uint32_t floats_used,
                          uint32_t stack_offset) {
    uint32_t gp_base, fp_base, index;

    lowering->arm64.variadic_gp_slot = mir_slot(lowering->machine, ARM64_VA_GP_SIZE, 16);
    lowering->arm64.variadic_fp_slot = mir_slot(lowering->machine, ARM64_VA_FP_SIZE, 16);
    lowering->arm64.variadic_stack_offset = stack_offset;
    lowering->arm64.variadic_gr_offs = -(int32_t)(8 * (ARM64_INT_ARGS - ints_used));
    lowering->arm64.variadic_vr_offs = -(int32_t)(16 * (ARM64_FLOAT_ARGS - floats_used));

    gp_base = frame_address(lowering, lowering->arm64.variadic_gp_slot);
    for (index = 0; index < ARM64_INT_ARGS; index++)
        arm64_store(lowering,
                   index ? lower_binary_reg(lowering, ARM64_ADD, 8, gp_base, arm64_number(lowering, 8 * index))
                         : gp_base,
                   X0 + index, 8);
    fp_base = frame_address(lowering, lowering->arm64.variadic_fp_slot);
    for (index = 0; index < ARM64_FLOAT_ARGS; index++)
        arm64_store(lowering,
                   index ? lower_binary_reg(lowering, ARM64_ADD, 8, fp_base, arm64_number(lowering, 16 * index))
                         : fp_base,
                   V0 + index, 8);
}

static void save_windows_variadic(Lowering *lowering, uint32_t ints_used, uint64_t stack_offset) {
    uint32_t registers = ARM64_INT_ARGS - ints_used;
    int64_t offset = (int64_t)stack_offset - 8 * (int64_t)registers;
    lowering->arm64.variadic_stack_offset = offset;
    lowering->machine->variadic_save_size = round_up(8 * (uint64_t)registers, 16);
    while (ints_used < ARM64_INT_ARGS) {
        lower_emit(lowering, ARM64_STR, 8, mir_memory(MIR_ARGUMENTS, offset), mir_reg(X0 + ints_used++));
        offset += 8;
    }
}

/* ---------------- entry ---------------- */

void arm64_entry(Lowering *lowering) {
    const IrFunction *function = lowering->function;
    uint32_t ints_used = 0, floats_used = 0, index;
    uint64_t stack_offset = 0;
    bool windows_variadic = lowering->compiler->windows && (function->flags & IR_FUNCTION_VARIADIC);

    if (function->return_type != IR_VOID && aggregate(lowering, function->return_type) &&
        is_indirect_aggregate(lowering, function->return_type, false)) {
        lowering->result_pointer = lower_new_reg(lowering, MIR_INT);
        arm64_copy(lowering, lowering->result_pointer, X8);
    }
    if (function->environment)
        arm64_copy(lowering, lowering->local_registers[function->environment], environment_register(lowering));
    for (index = 0; index < function->parameters.length; index++) {
        const IrParameter *parameter = &function->parameters.data[index];
        Place place = place_argument(lowering, parameter->type, &ints_used, &floats_used, false, windows_variadic);
        uint64_t stack_start = place.stack ? next_stack_place(&place, &stack_offset) : 0;
        bool wide = wide_integer_bits(lowering->compiler, parameter->type) != 0;
        uint32_t destination, source;
        if (!parameter->local) continue;
        destination = lowering->local_registers[parameter->local];
        if (wide || aggregate(lowering, parameter->type)) {
            if (wide) {
                WideReg value = place.stack
                                 ? load_wide_argument(lowering, MIR_ARGUMENTS, (int64_t)stack_start)
                                 : (WideReg){place.first_reg, place.first_reg + 1};
                wide_copy(lowering, wide_pair(destination), value);
            } else if (place.indirect) {
                if (place.stack) {
                    lower_emit(lowering, ARM64_LDR, 8, mir_reg(destination),
                               mir_memory(MIR_ARGUMENTS, (int64_t)stack_start));
                } else {
                    arm64_copy(lowering, destination, place.first_reg);
                }
            } else {
                uint32_t values[HFA_MAX], chunk, address;
                if (place.stack) {
                    uint32_t stack_address = lower_new_reg(lowering, MIR_INT);
                    lower_emit(lowering, ARM64_LEA, 8, mir_reg(stack_address),
                               mir_memory(MIR_ARGUMENTS, (int64_t)stack_start));
                    load_place(lowering, &place, stack_address, lowering->compiler->layouts[parameter->type].size, values);
                } else {
                    for (chunk = 0; chunk < place.count; chunk++) values[chunk] = place.first_reg + chunk;
                }
                address = frame_address(lowering, frame_slot(lowering, parameter->type));
                store_place(lowering, &place, address, values);
                arm64_copy(lowering, destination, address);
            }
            continue;
        }
        source = place.first_reg;
        if (place.stack) {
            unsigned width = parameter->type == IR_F32 ? 4 : (unsigned)place.stack_size;
            int opcode = width == 1 ? ARM64_LDRB : width == 2 ? ARM64_LDRH : ARM64_LDR;
            source = destination;
            lower_emit(lowering, opcode, width == 8 ? 8 : 4, mir_reg(source),
                       mir_memory(MIR_ARGUMENTS, (int64_t)stack_start));
        }
        if (windows_variadic && place.is_float && !place.stack) {
            lower_emit(lowering, ARM64_FMOV, parameter->type == IR_F32 ? 4 : 8, mir_reg(destination), mir_reg(source));
            continue;
        }
        if (parameter->valist && (lowering->compiler->macos || lowering->compiler->windows)) {
            uint32_t list = frame_address(lowering, mir_slot(lowering->machine, 8, 8));
            arm64_store(lowering, list, source, 8);
            source = list;
        }
        if (destination != source) arm64_copy(lowering, destination, source);
    }
    if (stack_offset > FRAME_LIMIT)
        compile_error(lowering->compiler, lowering->line, "the parameters are too large");
    else if (function->flags & IR_FUNCTION_VARIADIC) {
        if (windows_variadic)
            save_windows_variadic(lowering, ints_used, stack_offset);
        else if (lowering->compiler->macos)
            lowering->arm64.variadic_stack_offset = (uint32_t)round_up(stack_offset, 8);
        else
            save_variadic(lowering, ints_used, floats_used, (uint32_t)stack_offset);
    }
}

/* ---------------- call ---------------- */

void arm64_call(Lowering *lowering, const IrInstruction *instruction) {
    bool result_is_aggregate = instruction->type != IR_VOID && aggregate(lowering, instruction->type);
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    bool imported = lowering->compiler->windows && symbol && (symbol->flags & IR_SYMBOL_IMPORT);
    bool windows_variadic = lowering->compiler->windows && (instruction->flags & IR_FLAG_VARIADIC);
    uint32_t callee = 0, environment = 0, index, ints_used = 0, floats_used = 0;
    uint64_t stack_size = 0, stack_offset, used = 0;
    int64_t stack_bytes;
    WideReg *values = arena_alloc(&lowering->machine->arena, (size_t)instruction->count * sizeof *values);
    Place result_place = {0};
    uint32_t result_pointer = 0;

    if (instruction->second) environment = arm64_value(lowering, instruction->second, IR_PTR);
    if (result_is_aggregate) {
        uint32_t no_ints = 0, no_floats = 0;
        result_place = place_aggregate(lowering, instruction->type, &no_ints, &no_floats, false);
        if (result_place.indirect) {
            int64_t slot = mir_slot(lowering->machine, lowering->compiler->layouts[instruction->type].size,
                                    lowering->compiler->layouts[instruction->type].align);
            result_pointer = lower_new_reg(lowering, MIR_INT);
            lower_emit(lowering, ARM64_LEA, 8, mir_reg(result_pointer), mir_memory(MIR_FRAME, slot));
        }
    }
    if (imported) callee = arm64_symbol_address(lowering, symbol);
    else if (!symbol) callee = arm64_value(lowering, instruction->first, IR_PTR);

    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        uint32_t wide_bits = wide_integer_bits(lowering->compiler, argument->type);
        if (argument->valist && (lowering->compiler->macos || lowering->compiler->windows)) {
            values[index].lo = arm64_load(lowering, arm64_address(lowering, argument->value), 8, MIR_INT);
            continue;
        }
        if (aggregate(lowering, argument->type)) {
            uint32_t source = arm64_value(lowering, argument->value, argument->type);
            values[index].lo = is_indirect_aggregate(lowering, argument->type, windows_variadic)
                                 ? copy_aggregate(lowering, argument->type, source)
                                 : source; /* the structure's own address; chunked below */
            continue;
        }
        if (wide_bits) {
            values[index] = wide_value(lowering, argument->value);
            values[index].hi = arm64_extend_reg(lowering, values[index].hi, wide_bits - 64, false, 8);
        } else {
            values[index].lo = argument->extension != IR_EXTENSION_NONE
                                 ? arm64_extended(lowering, argument->value, argument->type,
                                                  argument->extension == IR_EXTENSION_SEXT, 4)
                                 : arm64_value(lowering, argument->value, argument->type);
        }
    }

    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        Place place = place_argument(lowering, argument->type, &ints_used, &floats_used,
                                     darwin_unnamed(lowering, instruction, index), windows_variadic);
        if (place.stack) next_stack_place(&place, &stack_size);
    }
    if (stack_size > FRAME_LIMIT) {
        compile_error(lowering->compiler, lowering->line, "the arguments are too large");
        return;
    }
    stack_bytes = (int64_t)round_up(stack_size, 16);
    if (stack_bytes) {
        uint32_t size = arm64_number(lowering, (uint64_t)stack_bytes);
        if (lowering->compiler->windows && stack_bytes >= 4096) {
            uint32_t next = lower_binary_reg(lowering, ARM64_SUB, 8, SP, size);
            arm64_probe_stack(lowering, next);
            arm64_copy(lowering, SP, next);
        } else {
            lower_emit(lowering, ARM64_SUB, 8, mir_reg(SP), mir_reg(size));
        }
    }

    ints_used = 0;
    floats_used = 0;
    stack_offset = 0;
    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        Place place = place_argument(lowering, argument->type, &ints_used, &floats_used,
                                     darwin_unnamed(lowering, instruction, index), windows_variadic);
        uint64_t stack_start = place.stack ? next_stack_place(&place, &stack_offset) : 0;
        bool wide = wide_integer_bits(lowering->compiler, argument->type) != 0;
        if (wide || aggregate(lowering, argument->type)) {
            if (place.indirect) {
                if (place.stack) {
                    lower_emit(lowering, ARM64_STR, 8, mir_memory(SP, (int64_t)stack_start), mir_reg(values[index].lo));
                } else {
                    arm64_copy(lowering, place.first_reg, values[index].lo);
                    used |= MIR_BIT(place.first_reg);
                }
            } else {
                uint32_t chunk_values[HFA_MAX], chunk;
                if (wide) {
                    chunk_values[0] = values[index].lo;
                    chunk_values[1] = values[index].hi;
                } else {
                    load_place(lowering, &place, values[index].lo,
                              lowering->compiler->layouts[argument->type].size, chunk_values);
                }
                for (chunk = 0; chunk < place.count; chunk++) {
                    if (place.stack) {
                        int width = place.is_float ? (int)place.member_size : 8;
                        uint64_t offset = stack_start + chunk * (uint64_t)width;
                        lower_emit(lowering, ARM64_STR, width, mir_memory(SP, (int64_t)offset),
                                   mir_reg(chunk_values[chunk]));
                    } else {
                        uint32_t reg = place.first_reg + chunk;
                        arm64_copy(lowering, reg, chunk_values[chunk]);
                        used |= MIR_BIT(reg);
                    }
                }
            }
            continue;
        }
        if (place.stack) {
            unsigned width = argument->type == IR_F32 ? 4 : (unsigned)place.stack_size;
            store_stack_bytes(lowering, stack_start, width, values[index].lo);
        } else {
            if (windows_variadic && place.is_float)
                lower_emit(lowering, ARM64_FMOV, argument->type == IR_F32 ? 4 : 8,
                           mir_reg(place.first_reg), mir_reg(values[index].lo));
            else
                arm64_copy(lowering, place.first_reg, values[index].lo);
            used |= MIR_BIT(place.first_reg);
        }
    }
    if (result_pointer) {
        arm64_copy(lowering, X8, result_pointer);
        used |= MIR_BIT(X8);
    }
    if (environment) {
        uint32_t reg = environment_register(lowering);
        arm64_copy(lowering, reg, environment);
        used |= MIR_BIT(reg);
    }

    arm64_emit_call(lowering, symbol && !imported ? arm64_symbol_target(lowering, symbol->name) : mir_reg(callee), used);
    if (stack_bytes)
        lower_emit(lowering, ARM64_ADD, 8, mir_reg(SP), mir_reg(arm64_number(lowering, (uint64_t)stack_bytes)));

    if (instruction->result) {
        if (wide_integer_bits(lowering->compiler, instruction->type)) {
            set_wide_result(lowering, instruction, (WideReg){X0, X1});
        } else if (!result_is_aggregate) {
            arm64_copy(lowering, lowering->local_registers[instruction->result],
                      ir_type_is_float(instruction->type) ? V0 : X0);
        } else if (result_place.indirect) {
            arm64_copy(lowering, lowering->local_registers[instruction->result], result_pointer);
        } else {
            uint32_t chunk_values[HFA_MAX], chunk, address;
            int64_t slot = frame_slot(lowering, instruction->type);
            for (chunk = 0; chunk < result_place.count; chunk++)
                chunk_values[chunk] = result_place.first_reg + chunk;
            address = frame_address(lowering, slot);
            store_place(lowering, &result_place, address, chunk_values);
            arm64_copy(lowering, lowering->local_registers[instruction->result], address);
        }
    }
}

/* memcpy, memmove, memset from the C library. */
void arm64_call_libc(Lowering *lowering, const char *name, const uint32_t arguments[3]) {
    const IrSymbol *imported = runtime_import(lowering->compiler, name);
    MirOperand target = imported ? mir_reg(arm64_symbol_address(lowering, imported))
                                 : arm64_symbol_target(lowering, name);
    uint64_t used = 0;
    int index;

    for (index = 0; index < 3; index++) {
        arm64_copy(lowering, X0 + (uint32_t)index, arguments[index]);
        used |= MIR_BIT(X0 + (uint32_t)index);
    }
    arm64_emit_call(lowering, target, used);
}

/* ---------------- return ---------------- */

void arm64_return(Lowering *lowering, const IrInstruction *instruction) {
    IrType type = lowering->function->return_type;
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    uint64_t used = 0;
    MirInstruction *return_instruction;

    if (type != IR_VOID && instruction->first) {
        if (wide_bits) {
            WideReg value = wide_value(lowering, instruction->first);
            value.hi = arm64_extend_reg(lowering, value.hi, wide_bits - 64, false, 8);
            wide_copy(lowering, (WideReg){X0, X1}, value);
            used = MIR_BIT(X0) | MIR_BIT(X1);
        } else if (aggregate(lowering, type)) {
            uint32_t no_ints = 0, no_floats = 0;
            Place place = place_aggregate(lowering, type, &no_ints, &no_floats, false);
            uint32_t source = arm64_value(lowering, instruction->first, type);
            if (place.indirect) {
                uint32_t arguments[3];
                arguments[0] = lowering->result_pointer;
                arguments[1] = source;
                arguments[2] = arm64_number(lowering, lowering->compiler->layouts[type].size);
                arm64_call_libc(lowering, "memcpy", arguments);
            } else {
                uint32_t chunk_values[HFA_MAX], chunk;
                load_place(lowering, &place, source, lowering->compiler->layouts[type].size, chunk_values);
                for (chunk = 0; chunk < place.count; chunk++) {
                    uint32_t reg = place.first_reg + chunk;
                    arm64_copy(lowering, reg, chunk_values[chunk]);
                    used |= MIR_BIT(reg);
                }
            }
        } else {
            bool is_float = ir_type_is_float(type);
            bool extend = !is_float &&
                          (lowering->function->return_extension != IR_EXTENSION_NONE || type == IR_I1);
            uint32_t value = extend
                                ? arm64_extended(lowering, instruction->first, type,
                                                lowering->function->return_extension ==
                                                    IR_EXTENSION_SEXT,
                                                4)
                                : arm64_value(lowering, instruction->first, type);
            uint32_t result_register = is_float ? V0 : X0;
            arm64_copy(lowering, result_register, value);
            used = MIR_BIT(result_register);
        }
    }
    return_instruction = lower_emit0(lowering, ARM64_RET, 8);
    return_instruction->implicit_uses = used;
}

/* ---------------- variadic ---------------- */

static bool in_variadic(Lowering *lowering) {
    if (lowering->function->flags & IR_FUNCTION_VARIADIC) return true;
    compile_error(lowering->compiler, lowering->line, "vastart outside a variadic function");
    return false;
}

void arm64_vastart(Lowering *lowering, const IrInstruction *instruction) {
    uint32_t list = arm64_address(lowering, instruction->first);
    uint32_t value, address;
    if (!in_variadic(lowering)) return;

    /* stack (offset 0): the first true stack-passed argument beyond the
     * named ones -- the same address an ordinary MIR_ARGUMENTS-relative
     * LDR/STR already reaches for a stack-passed parameter above. */
    value = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_LEA, 8, mir_reg(value),
              mir_memory(MIR_ARGUMENTS, lowering->arm64.variadic_stack_offset));
    arm64_store(lowering, list, value, 8);
    if (lowering->compiler->macos || lowering->compiler->windows) return;

    /* gr_top (offset 8): one past the integer register save area. */
    value = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_LEA, 8, mir_reg(value),
              mir_memory(MIR_FRAME, lowering->arm64.variadic_gp_slot + ARM64_VA_GP_SIZE));
    arm64_store(lowering, lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, 8)), value, 8);

    /* vr_top (offset 16): one past the float register save area. */
    value = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_LEA, 8, mir_reg(value),
              mir_memory(MIR_FRAME, lowering->arm64.variadic_fp_slot + ARM64_VA_FP_SIZE));
    arm64_store(lowering, lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, 16)), value, 8);

    /* gr_offs/vr_offs (offsets 24/28): negative byte counts back to the
     * first unnamed register (see save_variadic, arm64_entry above). */
    address = lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, 24));
    arm64_store(lowering, address, arm64_number(lowering, (uint64_t)(int64_t)lowering->arm64.variadic_gr_offs), 4);
    address = lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, 28));
    arm64_store(lowering, address, arm64_number(lowering, (uint64_t)(int64_t)lowering->arm64.variadic_vr_offs), 4);
}

/* AAPCS64: a register's worth of slots while offs stays negative, the real
 * stack overflow area once it reaches zero -- the same two-area shape
 * x86-64 SysV's own va_arg already has here (x86_call.c's next_sysv), just
 * with the running count kept as a signed byte offset from gr_top/vr_top
 * instead of from a save area's own start. gr_offs/vr_offs are stored as a
 * plain 32-bit field (AAPCS64's own layout), so reading one back needs an
 * explicit sign extension (SXTW): a zero-extending load would turn a
 * negative count into a huge positive one and never branch to the register
 * path at all. */
static void next_aapcs64(Lowering *lowering, uint32_t list, bool is_float, uint32_t address) {
    int64_t offs_field = is_float ? 28 : 24, top_field = is_float ? 16 : 8, step = is_float ? 16 : 8;
    uint32_t registers_block = lower_new_block(lowering), stack_block = lower_new_block(lowering),
             done_block = lower_new_block(lowering);
    uint32_t raw_offs, offs, top, offs_address, stack_value;
    MirOperand stack_field;

    raw_offs = arm64_load(lowering,
                          lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, (uint64_t)offs_field)),
                          4, MIR_INT);
    offs = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_SXTW, 8, mir_reg(offs), mir_reg(raw_offs));
    lower_emit(lowering, ARM64_CMP, 8, mir_reg(offs), mir_reg(arm64_number(lowering, 0)));
    lower_flag_branch(lowering, ARM64_LT, registers_block, stack_block);

    lowering->block = registers_block;
    top = arm64_load(lowering,
                     lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, (uint64_t)top_field)),
                     8, MIR_INT);
    arm64_copy(lowering, address, lower_binary_reg(lowering, ARM64_ADD, 8, top, offs));
    offs_address = lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, (uint64_t)offs_field));
    arm64_store(lowering, offs_address,
               lower_binary_reg(lowering, ARM64_ADD, 8, offs, arm64_number(lowering, (uint64_t)step)), 4);
    lower_jump(lowering, done_block);

    lowering->block = stack_block;
    stack_field = mir_memory(list, 0);
    stack_value = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_LDR, 8, mir_reg(stack_value), stack_field);
    arm64_copy(lowering, address, stack_value);
    lower_emit(lowering, ARM64_STR, 8, stack_field,
              mir_reg(lower_binary_reg(lowering, ARM64_ADD, 8, stack_value, arm64_number(lowering, 8))));
    lower_jump(lowering, done_block);

    lowering->block = done_block;
}

static uint32_t align_argument(Lowering *lowering, uint32_t value) {
    uint32_t rounded = lower_binary_reg(lowering, ARM64_ADD, 8, value, arm64_number(lowering, 15));
    return lower_immediate(lowering, ARM64_AND, 8, rounded, -16);
}

static void cursor_vaarg(Lowering *lowering, const IrInstruction *instruction, uint32_t list) {
    IrType type = instruction->type;
    TypeLayout layout = lowering->compiler->layouts[type];
    bool composite = aggregate(lowering, type);
    bool indirect = composite && is_indirect_aggregate(lowering, type, lowering->compiler->windows);
    uint64_t size = indirect ? 8 : round_up(layout.size, 8);
    uint32_t address = arm64_load(lowering, list, 8, MIR_INT), result;
    if (!indirect && layout.align > 8) address = align_argument(lowering, address);
    arm64_store(lowering, list, lower_binary_reg(lowering, ARM64_ADD, 8, address, arm64_number(lowering, size)), 8);
    if (!instruction->result) return;
    result = lowering->local_registers[instruction->result];
    if (composite) {
        if (indirect) address = arm64_load(lowering, address, 8, MIR_INT);
        arm64_copy(lowering, result, address);
    } else if (wide_integer_bits(lowering->compiler, type)) {
        wide_copy(lowering, wide_pair(result), load_wide_argument(lowering, address, 0));
    } else {
        int reg_class = ir_type_is_float(type) ? MIR_FLOAT : MIR_INT;
        arm64_copy(lowering, result, arm64_load(lowering, address, layout.size, reg_class));
    }
}

/* A composite or wide integer consumes its entire register group or goes to the
 * stack. Both paths fill the same frame slot with its in-memory layout. */
static void next_aapcs64_aggregate(Lowering *lowering, uint32_t list, IrType type,
                                   uint32_t address) {
    Place place;
    int64_t offs_field, top_field;
    int32_t step, threshold;
    uint32_t registers_block, stack_block, done_block;
    uint32_t raw_offs, offs_address, offs, result_address;
    uint32_t values[HFA_MAX], index;

    aggregate_shape(lowering, type, &place, false);
    offs_field = place.is_float ? 28 : 24;
    top_field = place.is_float ? 16 : 8;
    step = place.is_float ? 16 : 8;
    result_address = frame_address(lowering, frame_slot(lowering, type));
    if (!place.count) {
        arm64_copy(lowering, address, result_address);
        return;
    }

    offs_address = lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, (uint64_t)offs_field));
    raw_offs = arm64_load(lowering, offs_address, 4, MIR_INT);
    offs = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, ARM64_SXTW, 8, mir_reg(offs), mir_reg(raw_offs));
    if (!place.is_float && place.alignment == 16) offs = align_argument(lowering, offs);

    registers_block = lower_new_block(lowering);
    stack_block = lower_new_block(lowering);
    done_block = lower_new_block(lowering);
    /* every register this structure needs must still be unnamed: the LAST
     * one it would take, offs + (count-1)*step, must still be negative --
     * exactly next_aapcs64's own offs < 0 test when count is 1. */
    threshold = -(int32_t)((place.count - 1) * (uint32_t)step);
    lower_emit(lowering, ARM64_CMP, 8, mir_reg(offs),
              mir_reg(arm64_number(lowering, (uint64_t)(int64_t)threshold)));
    lower_flag_branch(lowering, ARM64_LT, registers_block, stack_block);

    lowering->block = registers_block;
    {
        uint32_t top = arm64_load(
            lowering, lower_binary_reg(lowering, ARM64_ADD, 8, list, arm64_number(lowering, (uint64_t)top_field)),
            8, MIR_INT);
        uint32_t base = lower_binary_reg(lowering, ARM64_ADD, 8, top, offs);
        for (index = 0; index < place.count; index++)
            values[index] = arm64_load(
                lowering,
                index ? lower_binary_reg(lowering, ARM64_ADD, 8, base,
                                     arm64_number(lowering, index * (uint64_t)step))
                      : base,
                place.is_float ? place.member_size : 8, place.is_float ? MIR_FLOAT : MIR_INT);
        arm64_store(lowering, offs_address,
                   lower_binary_reg(lowering, ARM64_ADD, 8, offs,
                                arm64_number(lowering, place.count * (uint64_t)step)),
                   4);
        store_place(lowering, &place, result_address, values);
    }
    lower_jump(lowering, done_block);

    lowering->block = stack_block;
    {
        MirOperand stack_field = mir_memory(list, 0);
        uint32_t stack_value = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, ARM64_LDR, 8, mir_reg(stack_value), stack_field);
        if (place.alignment == 16) stack_value = align_argument(lowering, stack_value);
        arm64_store(lowering, offs_address, arm64_number(lowering, 0), 4);
        load_place(lowering, &place, stack_value, lowering->compiler->layouts[type].size, values);
        lower_emit(lowering, ARM64_STR, 8, stack_field,
                  mir_reg(lower_binary_reg(lowering, ARM64_ADD, 8, stack_value,
                                       arm64_number(lowering, place.stack_size))));
        store_place(lowering, &place, result_address, values);
    }
    lower_jump(lowering, done_block);

    lowering->block = done_block;
    arm64_copy(lowering, address, result_address);
}

void arm64_vaarg(Lowering *lowering, const IrInstruction *instruction) {
    bool is_float = ir_type_is_float(instruction->type);
    uint32_t list = arm64_value(lowering, instruction->first, IR_PTR);
    uint32_t address = lower_new_reg(lowering, MIR_INT), result_register;

    if (instruction->type == IR_F32) {
        compile_error(lowering->compiler, lowering->line, "vaarg f32: read f64 and use fptrunc");
        return;
    }
    if (lowering->compiler->macos || lowering->compiler->windows) {
        cursor_vaarg(lowering, instruction, list);
        return;
    }
    result_register = instruction->result ? lowering->local_registers[instruction->result]
                                          : lower_new_reg(lowering, is_float ? MIR_FLOAT : MIR_INT);
    if (wide_integer_bits(lowering->compiler, instruction->type)) {
        next_aapcs64_aggregate(lowering, list, instruction->type, address);
        if (instruction->result) {
            WideReg value = load_wide_argument(lowering, address, 0);
            wide_copy(lowering, wide_pair(result_register), value);
        }
        return;
    }
    if (aggregate(lowering, instruction->type)) {
        /* An over-16-byte structure was already replaced by a pointer when
         * passed (AAPCS64 6.8.2 rule B.4): reading it back is exactly
         * reading any other pointer argument, never the multi-register
         * path below -- next_aapcs64 only computes where that pointer is
         * saved (register-save area or stack), the same as it does for any
         * scalar, so the pointer itself still needs loading from there. */
        if (is_indirect_aggregate(lowering, instruction->type, false)) {
            next_aapcs64(lowering, list, false, address);
            arm64_copy(lowering, result_register, arm64_load(lowering, address, 8, MIR_INT));
        } else {
            next_aapcs64_aggregate(lowering, list, instruction->type, result_register);
        }
        return;
    }
    next_aapcs64(lowering, list, is_float, address);

    if (is_float)
        arm64_copy(lowering, result_register, arm64_load(lowering, address, 8, MIR_FLOAT));
    else /* always the full 8 bytes: AAPCS64 gives every integer argument, named or not, a whole
         * register-sized slot (confirmed by the ordinary stack-argument path above, which never
         * reads fewer than 8 bytes for a narrower integer type either). */
        arm64_copy(lowering, result_register, arm64_load(lowering, address, 8, MIR_INT));
}
