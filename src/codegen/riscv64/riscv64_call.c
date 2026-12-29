/* RV64 LP64D. Named floats use fa0..fa7. A named aggregate or result
 * with one or two eligible leaves (including a float) uses the matching
 * register classes only if all required registers are free. Falling back
 * must leave both counters untouched.
 *
 * The integer convention uses a0..a7 and then the stack, including the
 * raw bits of unnamed floats. Aggregates up to 16 bytes can straddle a7
 * and the stack. Larger ones travel by pointer to a caller-owned copy.
 * An indirect result reserves a0 before we place the first argument.
 * Closures use t2 for the environment. */
#include "riscv64_lower.h"

static bool aggregate(const Lowering *lowering, IrType type) {
    return ir_type_is_aggregate(lowering->compiler->module, type);
}

/* Every general register a call may clobber: everything except sp, fp and
 * ra, which the prologue and epilogue preserve unconditionally, and the
 * callee-saved registers find_saved() (riscv64_emit.c) asks to be saved
 * only when this function itself writes them. */
#define RISCV_CALL_CLOBBERED (~RISCV_CALLEE_SAVED & ~(MIR_BIT(RVSP) | MIR_BIT(RVFP) | MIR_BIT(RA)))

static void emit_call(Lowering *lowering, MirOperand target, uint64_t uses) {
    MirOperand none = {0};
    MirInstruction *call =
        lower_emit(lowering, target.kind == MIR_SYMBOL ? RISCV_CALL : RISCV_JALR, 8, target, none);
    call->implicit_uses = uses;
    call->implicit_definitions = RISCV_CALL_CLOBBERED;
}

/* ---------------- structures ---------------- */

typedef struct {
    bool is_float;
    uint32_t size;   /* true significant byte width: 1, 2, 4 or 8 */
    uint64_t offset; /* byte offset within the source structure */
} FpField;

typedef struct {
    FpField field[2];
    uint32_t count;
} FpFields;

/* Finds this type's scalar leaves (struct and array nesting both
 * flattened, recursively, the same way aarch64's own hfa_base does for its
 * HFA rule), keeping each leaf's own register class and byte offset rather
 * than requiring one shared float type the way an HFA does. Stops and
 * returns false as soon as a third leaf, or any union, anywhere in the
 * type is found: the floating-point convention this feeds (place_aggregate)
 * is never eligible beyond two leaves, and a union is never eligible at
 * all ("Unions are never flattened and are always passed according to the
 * integer calling convention", psABI 2.1.2) -- which falls out for free
 * below, since IR_KIND_UNION matches neither recursing branch. *fields
 * starts zeroed. */
static bool fp_fields(const Lowering *lowering, IrType type, uint64_t base_offset, FpFields *fields) {
    const IrTypeInfo *type_info;
    uint64_t index;

    if (ir_type_is_scalar(lowering->compiler->module, type)) {
        uint64_t size = lowering->compiler->layouts[type].size;
        if (fields->count == 2 || size > 8) return false;
        fields->field[fields->count].is_float = ir_type_is_float(type);
        fields->field[fields->count].size = (uint32_t)size;
        fields->field[fields->count].offset = base_offset;
        fields->count++;
        return true;
    }
    type_info = &lowering->compiler->module->types.data[type];
    if (type_info->kind == IR_KIND_STRUCT) {
        for (index = 0; index < type_info->field_count; index++)
            if (!fp_fields(lowering, type_info->fields[index],
                          base_offset + field_offset(lowering->compiler, type, (uint32_t)index), fields))
                return false;
        return true;
    }
    if (type_info->kind == IR_KIND_ARRAY) {
        uint64_t element_size = lowering->compiler->layouts[type_info->element].size;
        for (index = 0; index < type_info->count; index++)
            if (!fp_fields(lowering, type_info->element, base_offset + index * element_size, fields))
                return false;
        return true;
    }
    return false; /* union, opaque, valist: never eligible */
}

typedef struct {
    bool is_float;
    uint32_t size;   /* true significant byte width: 1, 2, 4 or 8 */
    uint64_t offset; /* byte offset within the source structure */
    bool in_register;
    uint32_t reg; /* a0.. or fa0..; meaningful only when in_register */
} Chunk;

typedef struct {
    bool indirect;  /* the value transferred is a pointer to a copy, not the structure itself */
    uint32_t count; /* 1 or 2 chunks */
    Chunk chunk[2];
} Place;

/* Where a composite or wide integer argument, parameter or result goes
 * next: see the file comment above for the rules this follows. ints_used
 * and floats_used advance the way the psABI's own argument-register
 * counters do; once a class's budget is exhausted everything of that class
 * from here on goes to the stack, since the counters only ever grow. */
static Place place_aggregate(const Lowering *lowering, IrType type, bool named, uint32_t *ints_used,
                             uint32_t *floats_used) {
    TypeLayout layout = lowering->compiler->layouts[type];
    uint64_t size = layout.size;
    FpFields fields = {0};
    Place place = {0};
    uint32_t i, need_int = 0, need_float = 0;
    bool eligible, fits;

    fits = fp_fields(lowering, type, 0, &fields); /* false: a third leaf or a union was found
                                                    * somewhere, however many fields.count shows */
    /* A single leaf is only eligible if it is itself a float (the "single
     * real" rule): a lone int leaf -- e.g. a struct whose only field is an
     * i32, widened to 16 bytes by an explicit alignment -- must fall
     * through to the general path below instead. This was missing before
     * (only the int+int pair was excluded), so a lone-int-leaf structure
     * wrongly consumed a single integer register here instead of the two
     * the general path (and the real psABI, and riscv64-gcc) gives it,
     * desynchronizing the register assignment of every parameter after it
     * -- confirmed under qemu-riscv64 by a crash reading whatever followed
     * a `struct align 16 { i32 }` parameter. */
    eligible = fits && named && fields.count >= 1 &&
              (fields.count == 1 ? fields.field[0].is_float
                                 : (fields.field[0].is_float || fields.field[1].is_float));
    if (eligible) {
        for (i = 0; i < fields.count; i++)
            if (fields.field[i].is_float) need_float++; else need_int++;
        if (*ints_used + need_int <= RISCV_INT_ARGS && *floats_used + need_float <= RISCV_FLOAT_ARGS) {
            place.count = fields.count;
            for (i = 0; i < fields.count; i++) {
                place.chunk[i].is_float = fields.field[i].is_float;
                place.chunk[i].size = fields.field[i].size;
                place.chunk[i].offset = fields.field[i].offset;
                place.chunk[i].in_register = true;
                place.chunk[i].reg = fields.field[i].is_float ? (FA0 + (*floats_used)++)
                                                              : (A0 + (*ints_used)++);
            }
            return place;
        }
        /* short of registers: falls through to the plain rule below,
         * touching neither counter above (see the file comment). */
    }
    if (size > 2 * 8) {
        place.indirect = true;
        place.count = 1;
        place.chunk[0].size = 8;
        if (*ints_used < RISCV_INT_ARGS) {
            place.chunk[0].in_register = true;
            place.chunk[0].reg = A0 + (*ints_used)++;
        }
        return place;
    }
    /* A 16-byte-aligned variadic aggregate starts in an even-numbered
     * register pair. With only a7 left, leave it unused and pass this and
     * all subsequent variadic arguments on the stack. */
    if (!named && layout.align == 16)
        *ints_used = (*ints_used + 1) & ~1u;
    place.count = size <= 8 ? 1 : 2;
    for (i = 0; i < place.count; i++) {
        place.chunk[i].offset = (uint64_t)i * 8;
        place.chunk[i].size = (uint32_t)(i + 1 < place.count ? 8 : size - i * 8);
        if (*ints_used < RISCV_INT_ARGS) {
            place.chunk[i].in_register = true;
            place.chunk[i].reg = A0 + (*ints_used)++;
        }
        /* else stays off: the stack, matching the psABI's own words for
         * this case -- "if only one register is free, the first XLEN bits
         * go in it and the rest go on the stack". */
    }
    return place;
}

static bool is_indirect_aggregate(const Lowering *lowering, IrType type) {
    return lowering->compiler->layouts[type].size > 2 * 8;
}

static uint64_t align_stack_aggregate(const Lowering *lowering, IrType type, const Place *place,
                                      uint64_t offset) {
    if (!place->indirect && !place->chunk[place->count - 1].in_register &&
        lowering->compiler->layouts[type].align > 8)
        return round_up(offset, 16);
    return offset;
}

/* Reads up to 8 bytes starting at address+offset into one register without
 * reading past them: the largest aligned power-of-two piece, combined with
 * a shifted read of the rest. Needed because a structure's own size is
 * rarely a clean power of two, and its own memory (unlike a frame slot this
 * file allocates itself, always rounded up) is never padded past its true
 * size. */
static uint32_t load_bytes(Lowering *lowering, uint32_t address, uint64_t offset, uint64_t size) {
    uint64_t piece = size >= 8 ? 8 : size >= 4 ? 4 : size >= 2 ? 2 : 1;
    uint32_t piece_address =
        offset ? lower_binary_reg(lowering, RISCV_ADD, 8, address, riscv64_number(lowering, offset))
              : address;
    uint32_t result = riscv64_load(lowering, piece_address, piece, MIR_INT);
    uint32_t high;
    if (piece == size) return result;
    high = load_bytes(lowering, address, offset + piece, size - piece);
    high = lower_immediate(lowering, RISCV_SLL, 8, high, piece * 8);
    return lower_binary_reg(lowering, RISCV_OR, 8, high, result);
}

/* Reads place->count registers' worth of a structure's bytes starting at
 * `address`: each chunk at its own recorded offset (not assumed
 * sequential, since an FP-eligible pair's two leaves need not be adjacent),
 * a plain load for a float chunk (always exactly 4 or 8 bytes by
 * construction) or load_bytes's byte-precise read for an integer one. */
static void load_place(Lowering *lowering, const Place *place, uint32_t address, uint32_t *values) {
    uint32_t index;
    for (index = 0; index < place->count; index++) {
        const Chunk *chunk = &place->chunk[index];
        uint32_t chunk_address =
            chunk->offset ? lower_binary_reg(lowering, RISCV_ADD, 8, address,
                                           riscv64_number(lowering, chunk->offset))
                         : address;
        values[index] = chunk->is_float ? riscv64_load(lowering, chunk_address, chunk->size, MIR_FLOAT)
                                        : load_bytes(lowering, address, chunk->offset, chunk->size);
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

/* A frame slot's address as a value: RISCV_LEA builds it through the same
 * t6-scratch mechanism an ordinary out-of-range load or store already
 * falls back on at print time (riscv64_emit.c), so this is not strictly
 * needed for correctness here the way aarch64's equivalent fix was -- it is
 * kept anyway so the structure chunks below can address through a register
 * plus RISCV_ADD, the same style every other address in this backend
 * already uses (see the file comment on riscv64.h), and so riscv64_load/
 * riscv64_store (which only ever take a register address) stay reusable
 * as-is. */
static uint32_t frame_address(Lowering *lowering, int64_t slot) {
    uint32_t address = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, RISCV_LEA, 8, mir_reg(address), mir_memory(MIR_FRAME, slot));
    return address;
}

/* The reverse of load_place, into a frame slot of this file's own making
 * (see frame_slot and frame_address): each chunk's own recorded size, never
 * a blind 8 bytes for an integer chunk -- an FP-eligible pair's integer
 * leaf can be as narrow as 4 bytes at an offset the frame slot's own
 * rounding does not cover (a {f32, i32} pair is 8 bytes exactly, with the
 * i32 leaf at offset 4: writing it with a full 8-byte store would reach
 * 4 bytes past the allocation). The general flat path's own chunks, by
 * contrast, are always a whole register wide except possibly the last, so
 * this is exact there too, never a needless narrowing. */
static void store_place(Lowering *lowering, const Place *place, uint32_t address, const uint32_t *values) {
    uint32_t index;
    for (index = 0; index < place->count; index++) {
        const Chunk *chunk = &place->chunk[index];
        uint64_t width = chunk->size;
        uint32_t chunk_address =
            chunk->offset ? lower_binary_reg(lowering, RISCV_ADD, 8, address,
                                           riscv64_number(lowering, chunk->offset))
                         : address;
        riscv64_store(lowering, chunk_address, values[index], width);
    }
}

/* Copies a >16-byte structure argument into a fresh frame slot of its own
 * (the psABI requires the caller to make an independent copy) and returns
 * that copy's address: the pointer actually passed. */
static uint32_t copy_aggregate(Lowering *lowering, IrType type, uint32_t source) {
    TypeLayout layout = lowering->compiler->layouts[type];
    int64_t slot = mir_slot(lowering->machine, layout.size ? layout.size : 1, layout.align);
    uint32_t destination = lower_new_reg(lowering, MIR_INT);
    uint32_t arguments[3];
    lower_emit(lowering, RISCV_LEA, 8, mir_reg(destination), mir_memory(MIR_FRAME, slot));
    arguments[0] = destination;
    arguments[1] = source;
    arguments[2] = riscv64_number(lowering, layout.size);
    riscv64_call_runtime(lowering, "memcpy", arguments, 3);
    return destination;
}

/* ---------------- entry ---------------- */

void riscv64_entry(Lowering *lowering) {
    const IrFunction *function = lowering->function;
    uint32_t ints_used = 0, floats_used = 0, stack_offset = 0, index;

    if (function->return_type != IR_VOID && aggregate(lowering, function->return_type) &&
        is_indirect_aggregate(lowering, function->return_type)) {
        ints_used = 1; /* a0 reserved for the hidden pointer, ahead of any real parameter */
        lowering->result_pointer = lower_new_reg(lowering, MIR_INT);
        riscv64_copy(lowering, lowering->result_pointer, A0);
    }
    /* env is a hidden pointer in its own register, outside the base integer
     * calling convention's argument registers: t2, confirmed against
     * riscv64-gcc's own choice of static chain register for a nested
     * function (a GNU C extension) called directly rather than through a
     * trampoline. t2 stays in the ordinary allocatable set (unlike
     * aarch64's x18): it is read here and written at the one call site
     * that supplies it, exactly the same way an ordinary argument register
     * is read/written at fixed points while remaining otherwise allocatable
     * -- the same shape x86-64's own R10 already has here. */
    if (function->environment) riscv64_copy(lowering, lowering->local_registers[function->environment], T2);
    for (index = 0; index < function->parameters.length; index++) {
        const IrParameter *parameter = &function->parameters.data[index];
        bool is_float = ir_type_is_float(parameter->type);
        bool wide = wide_integer_bits(lowering->compiler, parameter->type) != 0;
        uint32_t destination;
        if (wide || aggregate(lowering, parameter->type)) {
            Place place;
            uint32_t chunk;
            if (!parameter->local) continue;
            place = place_aggregate(lowering, parameter->type, true, &ints_used, &floats_used);
            destination = lowering->local_registers[parameter->local];
            if (place.indirect) {
                if (place.chunk[0].in_register) {
                    riscv64_copy(lowering, destination, place.chunk[0].reg);
                } else {
                    lower_emit(lowering, RISCV_LD, 8, mir_reg(destination),
                                mir_memory(MIR_ARGUMENTS, (int64_t)stack_offset));
                    stack_offset += 8;
                }
            } else {
                uint32_t values[2], address;
                stack_offset = (uint32_t)align_stack_aggregate(lowering, parameter->type, &place,
                                                               stack_offset);
                for (chunk = 0; chunk < place.count; chunk++) {
                    if (place.chunk[chunk].in_register) {
                        values[chunk] = place.chunk[chunk].reg;
                    } else {
                        bool chunk_float = place.chunk[chunk].is_float;
                        int width = chunk_float ? (int)place.chunk[chunk].size : 8;
                        int opcode = chunk_float ? (width == 4 ? RISCV_FLW : RISCV_FLD) : RISCV_LD;
                        values[chunk] = lower_new_reg(lowering, chunk_float ? MIR_FLOAT : MIR_INT);
                        lower_emit(lowering, opcode, width, mir_reg(values[chunk]),
                                    mir_memory(MIR_ARGUMENTS, (int64_t)stack_offset));
                        stack_offset += 8;
                    }
                }
                if (wide) {
                    wide_copy(lowering, wide_pair(destination), (WideReg){values[0], values[1]});
                } else {
                    address = frame_address(lowering, frame_slot(lowering, parameter->type));
                    store_place(lowering, &place, address, values);
                    riscv64_copy(lowering, destination, address);
                }
            }
            continue;
        }
        if (!parameter->local) continue;
        destination = lowering->local_registers[parameter->local];
        if (is_float && floats_used < RISCV_FLOAT_ARGS) {
            riscv64_copy(lowering, destination, FA0 + floats_used++);
        } else if (ints_used < RISCV_INT_ARGS) {
            uint32_t source = A0 + ints_used++;
            if (is_float) {
                int width = riscv64_width(lowering, parameter->type);
                lower_emit(lowering, width == 4 ? RISCV_FMV_W_X : RISCV_FMV_D_X,
                            width, mir_reg(destination), mir_reg(source));
            } else {
                riscv64_copy(lowering, destination, source);
            }
        } else {
            int width = is_float ? riscv64_width(lowering, parameter->type) : 8;
            int opcode = is_float ? (width == 4 ? RISCV_FLW : RISCV_FLD) : RISCV_LD;
            lower_emit(lowering, opcode, width, mir_reg(destination),
                         mir_memory(MIR_ARGUMENTS, (int64_t)stack_offset));
            stack_offset += 8; /* every stack slot is a full 8-byte unit, float or int alike */
        }
        if (parameter->valist) {
            /* C passes the cursor by value, while IR takes its address. */
            MirOperand list = mir_memory(MIR_FRAME, mir_slot(lowering->machine, 8, 8));
            lower_emit(lowering, RISCV_SD, 8, list, mir_reg(destination));
            lower_emit(lowering, RISCV_LEA, 8, mir_reg(destination), list);
        }
    }
    if (function->flags & IR_FUNCTION_VARIADIC) {
        /* Every unnamed argument is passed through the integer convention
         * even when it is really a float (see the file comment above), so
         * only a0..a7 ever need saving here, never fa0..fa7. riscv64_emit.c's
         * prologue places this save area immediately below where
         * MIR_ARGUMENTS starts (growing the fixed ra/fp adjustment by
         * exactly its size), so a negative MIR_ARGUMENTS displacement reaches
         * it without a separate frame slot of its own: register ints_used
         * goes in the lowest address, a7 right next to the real incoming
         * stack arguments, both found by riscv64_vastart/riscv64_vaarg. */
        lowering->machine->variadic_save_size = 8 * (uint64_t)(RISCV_INT_ARGS - ints_used);
        lowering->first_variadic_argument = lowering->machine->variadic_save_size
                                                ? -(int64_t)lowering->machine->variadic_save_size
                                                : (int64_t)stack_offset;
        for (index = ints_used; index < RISCV_INT_ARGS; index++)
            lower_emit(lowering, RISCV_SD, 8,
                         mir_memory(MIR_ARGUMENTS, -8 * (int64_t)(RISCV_INT_ARGS - index)),
                         mir_reg(A0 + index));
    }
}

/* ---------------- call ---------------- */

void riscv64_call(Lowering *lowering, const IrInstruction *instruction) {
    bool result_is_aggregate = instruction->type != IR_VOID && aggregate(lowering, instruction->type);
    bool variadic = (instruction->flags & IR_FLAG_VARIADIC) != 0;
    const IrSymbol *symbol = ir_symbol_operand(lowering->compiler->module, instruction->first);
    uint32_t callee = 0, environment = 0, index, ints_used, floats_used, ints_base;
    uint64_t stack_size = 0, used = 0;
    int64_t stack_bytes, stack_offset;
    WideReg *values = arena_alloc(&lowering->machine->arena, (size_t)instruction->count * sizeof *values);
    /* true for a named (non-variadic), non-aggregate float argument: an
     * unnamed one travels through the integer convention below instead
     * (see the file comment). An aggregate argument is classified by
     * place_aggregate instead and ignores these two arrays. */
    bool *as_float =
        arena_alloc(&lowering->machine->arena, ((size_t)instruction->count + 1) * sizeof *as_float);
    uint8_t *widths =
        arena_alloc(&lowering->machine->arena, ((size_t)instruction->count + 1) * sizeof *widths);
    Place result_place = {0};
    uint32_t result_pointer = 0;
    bool result_indirect = false;

    if (instruction->second) environment = riscv64_value(lowering, instruction->second, IR_PTR);
    if (result_is_aggregate) {
        uint32_t no_ints = 0, no_floats = 0;
        result_place = place_aggregate(lowering, instruction->type, true, &no_ints, &no_floats);
        result_indirect = result_place.indirect;
        if (result_indirect) {
            int64_t slot = mir_slot(lowering->machine, lowering->compiler->layouts[instruction->type].size,
                                    lowering->compiler->layouts[instruction->type].align);
            result_pointer = lower_new_reg(lowering, MIR_INT);
            lower_emit(lowering, RISCV_LEA, 8, mir_reg(result_pointer), mir_memory(MIR_FRAME, slot));
        }
    }
    ints_base = result_indirect ? 1 : 0; /* a0 reserved for the hidden pointer, see the file comment */
    if (!symbol) callee = riscv64_value(lowering, instruction->first, IR_PTR);

    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        bool named = !variadic || index < instruction->third;
        bool is_float = ir_type_is_float(argument->type);
        uint32_t wide_bits = wide_integer_bits(lowering->compiler, argument->type);
        if (wide_bits) {
            values[index] = wide_value(lowering, argument->value);
            values[index].hi = riscv64_extend_reg(lowering, values[index].hi, wide_bits - 64, false);
            continue;
        }
        if (aggregate(lowering, argument->type)) {
            uint32_t source = riscv64_value(lowering, argument->value, argument->type);
            values[index].lo = is_indirect_aggregate(lowering, argument->type)
                                 ? copy_aggregate(lowering, argument->type, source)
                                 : source; /* the structure's own address; chunked below */
            continue;
        }
        as_float[index] = is_float && named;
        widths[index] = (uint8_t)(is_float ? riscv64_width(lowering, argument->type) : 8);
        if (argument->valist) {
            uint32_t list = riscv64_address(lowering, argument->value);
            values[index].lo = riscv64_load(lowering, list, 8, MIR_INT);
        } else if (is_float && !named) { /* bit-reinterpreted into a plain integer value, the way the
                                   * integer convention expects a variadic float argument */
            uint32_t float_value = riscv64_value(lowering, argument->value, argument->type);
            uint32_t bits = lower_new_reg(lowering, MIR_INT);
            lower_emit(lowering, widths[index] == 4 ? RISCV_FMV_X_W : RISCV_FMV_X_D,
                         widths[index], mir_reg(bits), mir_reg(float_value));
            values[index].lo = bits;
        } else if (is_float) {
            values[index].lo = riscv64_value(lowering, argument->value, argument->type);
        } else {
            values[index].lo = argument->extension != IR_EXTENSION_NONE
                                 ? lower_extended(lowering, argument->value, argument->type,
                                                    argument->extension == IR_EXTENSION_SEXT)
                                 : riscv64_value(lowering, argument->value, argument->type);
        }
    }

    ints_used = ints_base;
    floats_used = 0;
    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        bool named = !variadic || index < instruction->third;
        if (aggregate(lowering, argument->type) || wide_integer_bits(lowering->compiler, argument->type)) {
            Place place = place_aggregate(lowering, argument->type, named, &ints_used, &floats_used);
            uint32_t chunk;
            stack_size = align_stack_aggregate(lowering, argument->type, &place, stack_size);
            for (chunk = 0; chunk < place.count; chunk++)
                if (!place.chunk[chunk].in_register) stack_size += 8;
        } else if (as_float[index] && floats_used < RISCV_FLOAT_ARGS) {
            floats_used++;
        } else if (ints_used < RISCV_INT_ARGS) {
            ints_used++;
        } else {
            stack_size += 8;
        }
    }
    if (stack_size > FRAME_LIMIT) {
        compile_error(lowering->compiler, lowering->line, "the arguments are too large");
        return;
    }
    stack_bytes = (int64_t)round_up(stack_size, 16);
    if (stack_bytes)
        lower_emit(lowering, RISCV_SUB, 8, mir_reg(RVSP),
                     mir_reg(riscv64_number(lowering, (uint64_t)stack_bytes)));

    ints_used = ints_base;
    floats_used = 0;
    stack_offset = 0;
    for (index = 0; index < instruction->count; index++) {
        const IrArgument *argument = &lowering->function->arguments.data[instruction->extra + index];
        bool named = !variadic || index < instruction->third;
        bool wide = wide_integer_bits(lowering->compiler, argument->type) != 0;
        if (wide || aggregate(lowering, argument->type)) {
            Place place = place_aggregate(lowering, argument->type, named, &ints_used, &floats_used);
            if (place.indirect) {
                if (place.chunk[0].in_register) {
                    riscv64_copy(lowering, place.chunk[0].reg, values[index].lo);
                    used |= MIR_BIT(place.chunk[0].reg);
                } else {
                    lower_emit(lowering, RISCV_SD, 8, mir_memory(RVSP, stack_offset), mir_reg(values[index].lo));
                    stack_offset += 8;
                }
            } else {
                uint32_t chunk_values[2], chunk;
                stack_offset = (int64_t)align_stack_aggregate(lowering, argument->type, &place,
                                                              (uint64_t)stack_offset);
                if (wide) {
                    chunk_values[0] = values[index].lo;
                    chunk_values[1] = values[index].hi;
                } else {
                    load_place(lowering, &place, values[index].lo, chunk_values);
                }
                for (chunk = 0; chunk < place.count; chunk++) {
                    if (place.chunk[chunk].in_register) {
                        uint32_t reg = place.chunk[chunk].reg;
                        riscv64_copy(lowering, reg, chunk_values[chunk]);
                        used |= MIR_BIT(reg);
                    } else {
                        bool chunk_float = place.chunk[chunk].is_float;
                        int width = chunk_float ? (int)place.chunk[chunk].size : 8;
                        int opcode = chunk_float ? (width == 4 ? RISCV_FSW : RISCV_FSD) : RISCV_SD;
                        lower_emit(lowering, opcode, width, mir_memory(RVSP, stack_offset),
                                    mir_reg(chunk_values[chunk]));
                        stack_offset += 8;
                    }
                }
            }
            continue;
        }
        if (as_float[index] && floats_used < RISCV_FLOAT_ARGS) {
            uint32_t reg = FA0 + floats_used++;
            riscv64_copy(lowering, reg, values[index].lo);
            used |= MIR_BIT(reg);
        } else if (ints_used < RISCV_INT_ARGS) {
            uint32_t reg = A0 + ints_used++;
            if (as_float[index]) {
                int width = widths[index];
                lower_emit(lowering, width == 4 ? RISCV_FMV_X_W : RISCV_FMV_X_D,
                            width, mir_reg(reg), mir_reg(values[index].lo));
            } else {
                riscv64_copy(lowering, reg, values[index].lo);
            }
            used |= MIR_BIT(reg);
        } else {
            int width = as_float[index] ? widths[index] : 8;
            int opcode = as_float[index] ? (width == 4 ? RISCV_FSW : RISCV_FSD) : RISCV_SD;
            lower_emit(lowering, opcode, width, mir_memory(RVSP, stack_offset), mir_reg(values[index].lo));
            stack_offset += 8;
        }
    }
    if (result_pointer) {
        riscv64_copy(lowering, A0, result_pointer);
        used |= MIR_BIT(A0);
    }
    if (instruction->second) { /* A null environment uses x0. */
        riscv64_copy(lowering, T2, environment);
        used |= MIR_BIT(T2);
    }

    emit_call(lowering, symbol ? riscv64_symbol_target(symbol) : mir_reg(callee), used);
    if (stack_bytes)
        lower_emit(lowering, RISCV_ADD, 8, mir_reg(RVSP),
                     mir_reg(riscv64_number(lowering, (uint64_t)stack_bytes)));

    if (instruction->result) {
        if (wide_integer_bits(lowering->compiler, instruction->type)) {
            set_wide_result(lowering, instruction, (WideReg){A0, A1});
        } else if (!result_is_aggregate) {
            riscv64_copy(lowering, lowering->local_registers[instruction->result],
                        ir_type_is_float(instruction->type) ? FA0 : A0);
        } else if (result_indirect) {
            riscv64_copy(lowering, lowering->local_registers[instruction->result], result_pointer);
        } else {
            uint32_t chunk_values[2], chunk, address;
            int64_t slot = frame_slot(lowering, instruction->type);
            for (chunk = 0; chunk < result_place.count; chunk++)
                chunk_values[chunk] = result_place.chunk[chunk].reg;
            address = frame_address(lowering, slot);
            store_place(lowering, &result_place, address, chunk_values);
            riscv64_copy(lowering, lowering->local_registers[instruction->result], address);
        }
    }
}

/* Call a runtime routine whose arguments fit in integer registers. */
void riscv64_call_runtime(Lowering *lowering, const char *name, const uint32_t *arguments, uint32_t count) {
    MirOperand target = {0};
    uint64_t used = 0;
    uint32_t index;

    target.kind = MIR_SYMBOL;
    target.symbol = name;
    target.relocation = MIR_DIRECT;
    for (index = 0; index < count; index++) {
        riscv64_copy(lowering, A0 + index, arguments[index]);
        used |= MIR_BIT(A0 + index);
    }
    emit_call(lowering, target, used);
}

/* ---------------- return ---------------- */

void riscv64_return(Lowering *lowering, const IrInstruction *instruction) {
    IrType type = lowering->function->return_type;
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    uint64_t used = 0;
    MirInstruction *return_instruction;

    if (type != IR_VOID && instruction->first) {
        if (wide_bits) {
            WideReg value = wide_value(lowering, instruction->first);
            value.hi = riscv64_extend_reg(lowering, value.hi, wide_bits - 64, false);
            wide_copy(lowering, (WideReg){A0, A1}, value);
            used = MIR_BIT(A0) | MIR_BIT(A1);
        } else if (aggregate(lowering, type)) {
            uint32_t no_ints = 0, no_floats = 0;
            Place place = place_aggregate(lowering, type, true, &no_ints, &no_floats);
            uint32_t source = riscv64_value(lowering, instruction->first, type);
            if (place.indirect) {
                uint32_t arguments[3];
                arguments[0] = lowering->result_pointer;
                arguments[1] = source;
                arguments[2] = riscv64_number(lowering, lowering->compiler->layouts[type].size);
                riscv64_call_runtime(lowering, "memcpy", arguments, 3);
                /* unlike AAPCS64's x8, the psABI requires a0 to still hold
                 * the hidden pointer on return (confirmed under
                 * qemu-riscv64: riscv64-gcc explicitly saves and restores
                 * a0 around any call that would otherwise clobber it). */
                riscv64_copy(lowering, A0, lowering->result_pointer);
                used = MIR_BIT(A0);
            } else {
                uint32_t chunk_values[2], chunk;
                load_place(lowering, &place, source, chunk_values);
                for (chunk = 0; chunk < place.count; chunk++) {
                    uint32_t reg = place.chunk[chunk].reg;
                    riscv64_copy(lowering, reg, chunk_values[chunk]);
                    used |= MIR_BIT(reg);
                }
            }
        } else {
            /* Unlike x86-64/AAPCS64, where a narrower-than-register return
             * is read back through a sub-register view (EAX, W0) and
             * leftover high bits are harmless, the RV64 psABI itself
             * requires a 32-bit return value to already be sign-extended
             * across the full register, even when the C type is unsigned
             * (confirmed under qemu-riscv64: an optimizing caller reads the
             * result straight out of a0 and skips its own sign-extension,
             * trusting the callee). i8/i16 are different: docs/IR.md says
             * they need an explicit sext/zext from the frontend because
             * only it knows the intended sign, so IR_EXTENSION_NONE there
             * is left exactly as documented. */
            bool is_float = ir_type_is_float(type);
            bool needs_sext = lowering->function->return_extension == IR_EXTENSION_NONE &&
                              type == IR_I32;
            bool extend = !is_float && (lowering->function->return_extension != IR_EXTENSION_NONE ||
                                       type == IR_I1 || needs_sext);
            bool is_signed = lowering->function->return_extension == IR_EXTENSION_SEXT || needs_sext;
            uint32_t value = extend
                                ? lower_extended(lowering, instruction->first, type, is_signed)
                                : riscv64_value(lowering, instruction->first, type);
            uint32_t result_register = is_float ? FA0 : A0;
            riscv64_copy(lowering, result_register, value);
            used = MIR_BIT(result_register);
        }
    }
    return_instruction = lower_emit0(lowering, RISCV_RET, 8);
    return_instruction->implicit_uses = used;
}

/* ---------------- variadic ---------------- */

static bool in_variadic(Lowering *lowering) {
    if (lowering->function->flags & IR_FUNCTION_VARIADIC) return true;
    compile_error(lowering->compiler, lowering->line, "vastart outside a variadic function");
    return false;
}

/* A va_list is nothing but a pointer here (see the file comment on
 * riscv64_lower.h and riscv64_emit.c's prologue): the address of the next
 * unread argument. Start at the saved registers when available, or just
 * past the named stack arguments when all argument registers were used. */
void riscv64_vastart(Lowering *lowering, const IrInstruction *instruction) {
    MirOperand list = mir_memory(riscv64_address(lowering, instruction->first), 0);
    uint32_t first;
    if (!in_variadic(lowering)) return;
    first = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, RISCV_LEA, 8, mir_reg(first),
                mir_memory(MIR_ARGUMENTS, lowering->first_variadic_argument));
    lower_emit(lowering, RISCV_SD, 8, list, mir_reg(first));
}

/* The register save area and stack arguments are contiguous and share the
 * same layout. Align the cursor before fetching an aligned pair. */
static uint32_t take_pointer(Lowering *lowering, MirOperand list, uint64_t size, bool aligned_pair) {
    uint32_t address = lower_new_reg(lowering, MIR_INT);
    uint32_t next;

    lower_emit(lowering, RISCV_LD, 8, mir_reg(address), list);
    if (aligned_pair) {
        address = lower_binary_reg(lowering, RISCV_ADD, 8, address, riscv64_number(lowering, 15));
        address = lower_binary_reg(lowering, RISCV_AND, 8, address, riscv64_number(lowering, ~(uint64_t)15));
    }
    next = lower_binary_reg(lowering, RISCV_ADD, 8, address, riscv64_number(lowering, size));
    lower_emit(lowering, RISCV_SD, 8, list, mir_reg(next));
    return address;
}

void riscv64_vaarg(Lowering *lowering, const IrInstruction *instruction) {
    IrType type = instruction->type;
    bool is_float = ir_type_is_float(type);
    bool indirect = aggregate(lowering, type) && is_indirect_aggregate(lowering, type);
    TypeLayout layout = lowering->compiler->layouts[type];
    MirOperand list;
    uint32_t address, result_register;

    if (type == IR_F32) {
        compile_error(lowering->compiler, lowering->line, "vaarg f32: read f64 and use fptrunc");
        return;
    }
    list = mir_memory(riscv64_address(lowering, instruction->first), 0);
    address = take_pointer(lowering, list, !indirect && layout.size > 8 ? 16 : 8,
                           !indirect && layout.align == 16);
    if (!instruction->result) return;
    result_register = lowering->local_registers[instruction->result];

    if (aggregate(lowering, type)) {
        if (indirect) address = riscv64_load(lowering, address, 8, MIR_INT);
        riscv64_copy(lowering, result_register, address);
    } else if (wide_integer_bits(lowering->compiler, type)) {
        WideReg value;
        value.lo = riscv64_load(lowering, address, 8, MIR_INT);
        value.hi = lower_new_reg(lowering, MIR_INT);
        lower_emit(lowering, RISCV_LD, 8, mir_reg(value.hi), mir_memory(address, 8));
        wide_copy(lowering, wide_pair(result_register), value);
    } else if (is_float) {
        /* stored as the raw bits of an integer register: see the file
         * comment on riscv64_call.c -- a variadic float argument, here
         * always f64 (the frontend widens f32 itself, docs/IR.md), travels
         * through the integer convention even on the stack, so this is a
         * bitcast back, never a numeric conversion. */
        uint32_t raw = riscv64_load(lowering, address, 8, MIR_INT);
        lower_emit(lowering, RISCV_FMV_D_X, 8, mir_reg(result_register), mir_reg(raw));
    } else {
        /* always the full 8 bytes, exactly as a stack-passed integer
         * parameter is already read above: every value here was already
         * sign- or zero-extended to the full register by whoever placed it,
         * and only a full-width load reproduces those bits unambiguously
         * either way. */
        riscv64_copy(lowering, result_register, riscv64_load(lowering, address, 8, MIR_INT));
    }
}
