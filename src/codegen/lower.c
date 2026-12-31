/* Shared register assignments and instruction selection. */
#include <string.h>

#include "wide.h"

/* Each phi lists its predecessors once, even when several switch cases
 * share an edge. Group the copies by source instead of searching each list
 * again for every edge. Prepend in reverse to preserve phi order. */
static PhiMoves lower_phis(const IrFunction *function, Arena *arena) {
    PhiMoves moves = {0};
    for (uint32_t block = function->blocks.length; block > 0; block--) {
        const IrBlock *body = &function->blocks.data[block - 1];
        uint32_t count = 0;
        while (count < body->instructions.length && body->instructions.data[count].opcode == IR_OP_PHI) count++;
        while (count) {
            const IrInstruction *phi = &body->instructions.data[--count];
            if (!phi->result) continue;
            if (!moves.registers) {
                moves.registers = arena_alloc(arena, function->locals.length * sizeof *moves.registers);
                moves.inputs = arena_alloc(arena, function->blocks.length * sizeof *moves.inputs);
            }
            moves.registers[phi->result] = MIR_NO_REG;
            PhiMove *copies = arena_alloc(arena, phi->count * sizeof *copies);
            for (uint32_t index = 0; index < phi->count; index++) {
                IrIncoming input = function->incoming.data[phi->extra + index];
                if (!input.value) continue;
                const IrInstruction *end = ir_terminator(&function->blocks.data[input.block]);
                PhiEdges *edges = &moves.inputs[input.block];
                PhiMove **head = end->opcode == IR_OP_BR && end->second != block - 1
                                 ? &edges->second : &edges->first;
                copies[index] = (PhiMove){*head, phi->result, input.value};
                *head = &copies[index];
            }
        }
    }
    return moves;
}

void lower_init(Lowering *lowering, Compiler *compiler, const IrSymbol *symbol,
                MirFunction *machine, const LowerOps *ops) {
    const IrFunction *function = symbol->function;
    Arena *arena = &machine->arena;
    size_t registers = (size_t)function->locals.length * sizeof(uint32_t);
    uint32_t index;

    memset(lowering, 0, sizeof *lowering);
    lowering->compiler = compiler;
    lowering->symbol = symbol;
    lowering->function = function;
    lowering->machine = machine;
    lowering->line = symbol->line;
    lowering->ops = ops;
    lowering->word_size = (int)ir_target_pointer_bits(compiler->target) / 8;
    lowering->block = lower_new_block(lowering); /* receive parameters in the prologue */
    lowering->result_pointer = MIR_NO_REG;
    lowering->block_starts = arena_alloc(arena, (size_t)function->blocks.length * sizeof(uint32_t));
    lowering->local_registers = arena_alloc(arena, registers);
    lowering->phis = lower_phis(function, arena);
    for (index = 1; index < function->locals.length; index++) {
        IrType type = function->locals.data[index].type;
        int reg_class = lower_class(type);
        uint32_t words = 1;
        if (lowering->word_size == 4) {
            if (reg_class == MIR_FLOAT) continue; /* x87 values have stack slots instead. */
            uint32_t bits = wide_integer_bits(compiler, type);
            if (bits) words = (bits + 31) / 32;
        } else if (compiler->wide_integer && wide_integer_bits(compiler, type)) {
            words = 2;
        }
        lowering->local_registers[index] = mir_new_regs(machine, reg_class, words);
        if (lowering->phis.registers && lowering->phis.registers[index])
            lowering->phis.registers[index] = mir_new_regs(machine, reg_class, words);
    }
}

/* Duplicate literals can occupy different constant slots. */
static bool same_integer(const Compiler *compiler, IrOperand left, IrOperand right) {
    Int128 first, second;
    return left == right || (wide_integer_constant(compiler, left, &first) &&
                             wide_integer_constant(compiler, right, &second) &&
                             int128_compare(first, second) == 0);
}

/* A division always precedes a terminator. Combine adjacent results only
 * when the first assignment leaves both inputs intact, including at -O0. */
static Division division_outputs(const Compiler *compiler, const IrInstruction *first, uint32_t *index) {
    const IrInstruction *next = first + 1, *other = NULL;
    IrOperand result = first->result;
    bool is_signed = first->opcode == IR_OP_SDIV || first->opcode == IR_OP_SREM;
    bool quotient = first->opcode == IR_OP_SDIV || first->opcode == IR_OP_UDIV;
    int partner = quotient ? (is_signed ? IR_OP_SREM : IR_OP_UREM)
                           : (is_signed ? IR_OP_SDIV : IR_OP_UDIV);
    if (next->opcode == partner && first->type == next->type && result && next->result &&
        result != next->result && result != first->first && result != first->second &&
        same_integer(compiler, first->first, next->first) &&
        same_integer(compiler, first->second, next->second)) {
        other = next;
        (*index)++;
    }
    return (Division){quotient ? first : other, quotient ? other : first, is_signed};
}

/* Compute floor(2^exponent / divisor) and the remainder using portable C11.
 * Each bit above 63 doubles the remainder and appends one quotient bit. */
static uint64_t scaled_reciprocal(uint64_t divisor, unsigned exponent, uint64_t *remainder) {
    unsigned extra = exponent > 63 ? exponent - 63 : 0;
    uint64_t scale = UINT64_C(1) << (exponent - extra);
    uint64_t multiplier = scale / divisor, rest = scale % divisor;
    for (unsigned bit = 0; bit < extra; bit++) {
        bool carry = rest >= divisor - rest;
        multiplier = 2 * multiplier + carry;
        rest = 2 * rest - (carry ? divisor : 0);
    }
    *remainder = rest;
    return multiplier;
}

/* For a positive non-power-of-two divisor use floor(log2(divisor)) extra
 * bits of precision. The reciprocal is exact enough if rounding it up
 * introduces an error smaller than 1/divisor at the largest dividend. */
static uint32_t reciprocal_quotient(Lowering *lowering, uint32_t dividend, uint64_t divisor,
                                    unsigned bits, unsigned shift, bool sign) {
    const LowerOps *ops = lowering->ops;
    unsigned width = 8u * lowering->word_size;
    bool narrow = bits <= width / 2;
    unsigned exponent = (narrow ? bits : width) + shift;
    uint64_t rest;
    uint64_t multiplier = scaled_reciprocal(divisor, exponent, &rest);
    bool correct = !sign && divisor - rest > (UINT64_C(1) << shift);
    uint32_t product;
    if (narrow) {
        /* A full product fits. Where rounding up fails, round down and
         * increment the widened dividend, including at the unsigned limit. */
        uint32_t input = correct ? wide_immediate(lowering, ops->add, dividend, 1) : dividend;
        if (!correct) multiplier++;
        product = wide_binary_reg(lowering, ops->mul, input, ops->word(lowering, multiplier));
        shift = exponent;
    } else {
        /* If we need one more bit, account for the implicit top bit of the
         * multiplier with the overflow-free average of dividend and product. */
        if (correct) multiplier = 2 * multiplier + (rest >= divisor - rest);
        uint32_t factor = ops->word(lowering, multiplier + 1);
        product = ops->multiply_high(lowering, dividend, factor, sign, NULL);
        if (correct) {
            uint32_t delta = wide_binary_reg(lowering, ops->sub, dividend, product);
            uint32_t half = wide_immediate(lowering, ops->shr, delta, 1);
            product = wide_binary_reg(lowering, ops->add, product, half);
        } else if (sign) {
            /* The positive multiplier has its sign bit set. */
            product = wide_binary_reg(lowering, ops->add, product, dividend);
        }
    }
    uint32_t quotient = wide_immediate(lowering, sign ? ops->sar : ops->shr, product, shift);
    if (!sign) return quotient;
    /* Rounding up overshoots even exact negative quotients. Truncate toward zero. */
    uint32_t negative = wide_immediate(lowering, ops->shr, dividend, width - 1);
    return wide_binary_reg(lowering, ops->add, quotient, negative);
}

static bool divide_constant(Lowering *lowering, const IrInstruction *instruction, Division outputs) {
    uint64_t divisor;
    if (!(lowering->function->flags & IR_FUNCTION_OPTIMIZED) ||
        !integer_constant(lowering->compiler, instruction->second, &divisor)) return false;
    unsigned bits = lower_bits(lowering, instruction->type);
    divisor = ir_extend(divisor, bits, outputs.is_signed);
    bool negative = outputs.is_signed && (divisor >> 63);
    if (negative) divisor = 0 - divisor;
    bool power = !(divisor & (divisor - 1));
    if (divisor < 2 || (power && !outputs.is_signed)) return false;

    const LowerOps *ops = lowering->ops;
    uint32_t dividend = lower_extended(lowering, instruction->first, instruction->type, outputs.is_signed);
    unsigned shift = alignment_power(divisor);
    uint32_t quotient;
    if (power) {
        /* Bias negative dividends before shifting so signed division truncates. */
        unsigned width = 8u * lowering->word_size;
        uint32_t mask = wide_immediate(lowering, ops->sar, dividend, width - 1);
        uint32_t bias = wide_immediate(lowering, ops->shr, mask, width - shift);
        uint32_t sum = wide_binary_reg(lowering, ops->add, dividend, bias);
        quotient = wide_immediate(lowering, ops->sar, sum, shift);
    } else {
        quotient = reciprocal_quotient(lowering, dividend, divisor, bits, shift, outputs.is_signed);
    }
    if (outputs.remainder) {
        uint32_t remainder;
        if (power) {
            uint32_t multiple = wide_immediate(lowering, ops->shl, quotient, shift);
            remainder = wide_binary_reg(lowering, ops->sub, dividend, multiple);
        } else {
            remainder = word_remainder(lowering, dividend, ops->word(lowering, divisor), quotient);
        }
        set_result(lowering, outputs.remainder, remainder);
    }
    if (outputs.quotient) {
        if (negative) quotient = wide_binary_reg(lowering, ops->sub, ops->word(lowering, 0), quotient);
        set_result(lowering, outputs.quotient, quotient);
    }
    return true;
}

static uint32_t lower_phi_results(Lowering *lowering, const IrBlock *block) {
    uint32_t index;
    for (index = 0; index < block->instructions.length; index++) {
        const IrInstruction *phi = &block->instructions.data[index];
        IrOperand result = phi->result;
        if (phi->opcode != IR_OP_PHI) break;
        if (result) lowering->ops->move_phi(lowering, result, 0);
    }
    return index;
}

static bool frame_address(const MirInstruction *in, int lea) {
    const MirOperand *dst = in->operands, *src = dst + 1;
    return in->opcode == lea && dst->kind == MIR_REG && mir_is_reg(dst->reg) &&
           dst->reg >= MIR_PHYSICAL_COUNT && dst->index == MIR_NO_REG &&
           src->kind == MIR_MEMORY && src->reg == MIR_FRAME && src->index == MIR_NO_REG;
}

/* 0 means unseen, 1 means used at entry or in multiple blocks. Count
 * redefinitions too, including the second input of two-address operations. */
static void note_block(uint32_t *owner, uint32_t reg, uint32_t block) {
    if (!mir_is_reg(reg) || reg < MIR_PHYSICAL_COUNT) return;
    if (!block || (owner[reg] && owner[reg] != block)) block = 1;
    owner[reg] = block;
}

/* Inlining can leave hundreds of frame addresses live at once. Keep the
 * slots, but compute each address in its sole consuming block. Restrict
 * this to forward-only control flow so no address moves into a loop. */
static void sink_frame_addresses(MirFunction *fn, int lea) {
    if (!fn->frame_size || fn->blocks.length <= 2) return;
    MirBlock *entry = &fn->blocks.data[1]; /* block 0 receives parameters */
    uint32_t count = 0;
    for (uint32_t i = 0; i < entry->instructions.length; i++)
        count += frame_address(&entry->instructions.data[i], lea);
    if (count < 16) return; /* Skip the extra scan on small frames. */

    size_t regs = (size_t)MIR_PHYSICAL_COUNT + fn->classes.length;
    uint32_t *owner = arena_array(&fn->arena, regs, sizeof *owner);
    for (uint32_t b = 0; b < fn->blocks.length; b++) {
        const MirBlock *body = &fn->blocks.data[b];
        for (uint32_t i = 0; i < body->successors.length; i++)
            if (body->successors.data[i] <= b) return;
        for (uint32_t i = 0; i < body->instructions.length; i++) {
            const MirInstruction *in = &body->instructions.data[i];
            if (body == entry && frame_address(in, lea)) continue;
            /* Inline asm also has explicit moves for its virtual inputs. */
            for (int j = 0; j < 2; j++) {
                const MirOperand *op = &in->operands[j];
                if (op->kind != MIR_REG && op->kind != MIR_MEMORY) continue;
                note_block(owner, op->reg, b);
                note_block(owner, op->index, b);
            }
        }
    }

    /* Make room once per block. Most blocks can reuse their storage. */
    uint32_t *prefix = arena_array(&fn->arena, fn->blocks.length, sizeof *prefix);
    for (uint32_t i = 0; i < entry->instructions.length; i++) {
        const MirInstruction *in = &entry->instructions.data[i];
        if (frame_address(in, lea)) prefix[owner[in->operands[0].reg]]++;
    }
    for (uint32_t b = 2; b < fn->blocks.length; b++) {
        if (!prefix[b]) continue;
        MirBlock *body = &fn->blocks.data[b];
        MirInstruction *old = body->instructions.data;
        uint32_t length = body->instructions.length + prefix[b];
        if (length > body->instructions.capacity) VECTOR_INIT(&fn->arena, body->instructions, length);
        memmove(body->instructions.data + prefix[b], old, body->instructions.length * sizeof *old);
        body->instructions.length = length;
        prefix[b] = 0;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < entry->instructions.length; i++) {
        MirInstruction *in = &entry->instructions.data[i];
        uint32_t b = frame_address(in, lea) ? owner[in->operands[0].reg] : 0;
        if (b > 1) fn->blocks.data[b].instructions.data[prefix[b]++] = *in;
        else entry->instructions.data[kept++] = *in;
    }
    entry->instructions.length = kept;
}

void lower_blocks(Lowering *lowering, const uint32_t *loop_ends,
                  LowerInstruction lower_instruction, CombineInstructions combine) {
    const IrFunction *function = lowering->function;
    uint32_t prologue = lowering->block, loop_end = 0;
    bool entry_runs_once = ir_entry_runs_once(function);
    for (uint32_t block = 0; block < function->blocks.length; block++) {
        if (lowering->compiler->failed) return;
        if (loop_ends && loop_ends[block] > loop_end) loop_end = loop_ends[block];
        lowering->in_loop = block < loop_end;
        lowering->block = lowering->block_starts[block] = lower_new_block(lowering);
        const IrBlock *body = &function->blocks.data[block];
        uint32_t count = body->instructions.length;
        for (uint32_t index = lower_phi_results(lowering, body); index < count && !lowering->compiler->failed;
             index++) {
            const IrInstruction *instruction = &body->instructions.data[index];
            uint32_t remaining = count - index;
            lowering->line = instruction->line;
            if (instruction->opcode >= IR_OP_SDIV && instruction->opcode <= IR_OP_UREM) {
                Division outputs = division_outputs(lowering->compiler, instruction, &index);
                uint32_t bits = wide_integer_bits(lowering->compiler, instruction->type);
                if (bits) lowering->ops->divide_words(lowering, instruction, bits, outputs);
                else if (!divide_constant(lowering, instruction, outputs))
                    lowering->ops->divide_scalar(lowering, instruction, outputs);
                continue;
            }
            if (combine && remaining > 1) {
                uint32_t consumed = combine(lowering, block, instruction, remaining);
                if (consumed) {
                    index += consumed - 1;
                    continue;
                }
            }
            if (remaining == 1) {
                uint64_t value = 1;
                lower_phi_inputs(lowering, block);
                if (instruction->opcode == IR_OP_JMP ||
                    (instruction->opcode == IR_OP_BR && integer_constant(lowering->compiler, instruction->first, &value))) {
                    lower_jump(lowering, mir_pending_block((value & 1) ? instruction->second : instruction->third));
                    continue;
                }
            }
            lower_instruction(lowering, instruction, block == 0 && entry_runs_once);
        }
    }
    if (lowering->compiler->failed) return;
    /* A target may append cached literals to the prologue while lowering the body. */
    lowering->block = prologue;
    lower_jump(lowering, mir_pending_block(0));
    mir_link_blocks(lowering->machine, lowering->block_starts, lowering->ops->jump, lowering->ops->branch);
    if (lowering->block_starts[0] == 1) sink_frame_addresses(lowering->machine, lowering->ops->lea);
}

void lower_count_locals(Lowering *lowering, unsigned flags) {
    IrFunction *function = lowering->symbol->function;
    Arena *arena = &lowering->machine->arena;
    size_t bytes = (size_t)function->locals.length * sizeof(uint32_t);
    uint32_t *definitions = NULL, *address_blocks = NULL;
    if (flags & COUNT_USES) lowering->use_counts = arena_alloc(arena, bytes);
    if (flags & TRACK_ADDRESSES) lowering->x86.address_blocks = address_blocks = arena_alloc(arena, bytes);
    if (flags & COUNT_DEFINITIONS) {
        /* Parameters and the closure environment may be reassigned at -O0. */
        lowering->x86.definition_counts = definitions = arena_alloc(arena, bytes);
        for (uint32_t index = 0; index < function->parameters.length; index++)
            definitions[function->parameters.data[index].local]++;
        if (function->environment) definitions[function->environment]++;
    }
    for (uint32_t block = 0; block < function->blocks.length; block++) {
        IrBlock *body = &function->blocks.data[block];
        for (uint32_t index = 0; index < body->instructions.length; index++) {
            IrInstruction *instruction = &body->instructions.data[index];
            if (definitions && instruction->result) definitions[instruction->result]++;
            if (!lowering->use_counts) continue;
            const IrOperand *operand;
            for (uint32_t input = 0; (operand = ir_operand(function, instruction, input)) != NULL; input++) {
                if (!*operand || ir_is_constant(*operand)) continue;
                lowering->use_counts[*operand]++;
                if (!address_blocks) continue;
                /* Record the sole block that uses this local as a memory address.
                 * Any other use rules out folding the address into a load or store. */
                bool address = (instruction->opcode == IR_OP_LOAD && input == 0) ||
                               (instruction->opcode == IR_OP_STORE && input == 1);
                uint32_t *owner = &address_blocks[*operand];
                *owner = address && (!*owner || *owner == block + 1) ? block + 1 : UINT32_MAX;
            }
        }
    }
}

void lower_jump(Lowering *lowering, int64_t target) {
    MirOperand none = {0};
    lower_emit(lowering, lowering->ops->jump, lowering->word_size, mir_block(target), none);
}

/* RISC-V branches test a register and use their own lowering. */
void lower_flag_branch(Lowering *lowering, int condition, int64_t if_true, int64_t otherwise) {
    MirOperand none = {0};
    MirInstruction *branch = lower_emit(lowering, lowering->ops->branch, lowering->word_size, mir_block(if_true), none);
    branch->condition = (uint8_t)condition;
    lower_jump(lowering, otherwise);
}

void lower_branch_out(Lowering *lowering, int condition, int64_t if_true) {
    uint32_t next = lower_new_block(lowering);
    lower_flag_branch(lowering, condition, if_true, next);
    lowering->block = next;
}

/* The caller has a single-use comparison that fits one condition code. */
bool lower_comparison_branch(Lowering *lowering, uint32_t block, const IrInstruction *first,
                             uint32_t remaining, int (*compare)(Lowering *, const IrInstruction *)) {
    const IrInstruction *end = first + remaining - 1;
    if (end->opcode != IR_OP_BR) return false;
    const IrInstruction *combine = remaining == 4 ? first + 2 : NULL;
    if (combine) {
        /* AND/OR can skip the second comparison only if it has no FP effects. */
        const IrInstruction *second = first + 1;
        const uint32_t *uses = lowering->use_counts;
        if ((combine->opcode != IR_OP_AND && combine->opcode != IR_OP_OR) || combine->type != IR_I1 ||
            !combine->result || end->first != combine->result || uses[combine->result] != 1 ||
            second->opcode > IR_OP_UGE || !lower_scalar_comparison(lowering, second) ||
            uses[second->result] != 1) return false;
        if (!((combine->first == first->result && combine->second == second->result) ||
              (combine->first == second->result && combine->second == first->result))) return false;
    } else if (remaining != 2 || end->first != first->result) {
        return false;
    } else if (lowering->phis.inputs && (end->second == block || end->third == block)) {
        /* Defer exit copies until the loop finishes, for either branch polarity. */
        PhiEdges edges = lowering->phis.inputs[block];
        bool repeat_on_true = end->second == block;
        const PhiMove *exit_moves = repeat_on_true ? edges.second : edges.first;
        if (exit_moves) {
            lower_phi_moves(lowering, repeat_on_true ? edges.first : edges.second);
            int condition = compare(lowering, first);
            lower_branch_out(lowering, repeat_on_true ? condition : condition ^ 1, mir_pending_block(block));
            lower_phi_moves(lowering, exit_moves);
            lower_jump(lowering, mir_pending_block(repeat_on_true ? end->third : end->second));
            return true;
        }
    }

    lower_phi_inputs(lowering, block);
    int condition = compare(lowering, first);
    if (combine) {
        bool conjunction = combine->opcode == IR_OP_AND;
        lower_branch_out(lowering, conjunction ? condition ^ 1 : condition,
                         mir_pending_block(conjunction ? end->third : end->second));
        condition = compare(lowering, first + 1);
    }
    lower_flag_branch(lowering, condition, mir_pending_block(end->second), mir_pending_block(end->third));
    return true;
}

static MirOperand count_mask(Lowering *lowering, int width, uint32_t mask, bool immediate) {
    uint64_t value = width == 4 ? mask : mask * UINT64_C(0x100000001);
    return immediate ? mir_immediate((int64_t)value) : mir_reg(lowering->ops->word(lowering, value));
}

/* Count bits in 2-, 4- and 8-bit groups, then sum the bytes by multiplication.
 * ARM64 encodes the masks in AND. x86 can also encode the 32-bit multiplier. */
uint32_t lower_popcount(Lowering *lowering, uint32_t value, int width) {
    const LowerOps *ops = lowering->ops;
    bool arm64 = ir_target_is_arm64(lowering->compiler->target);
    bool immediate = arm64 || width == 4;
    uint32_t right = ops->binary(lowering, ops->shr, width, value, mir_immediate(1));
    MirOperand pairs = count_mask(lowering, width, 0x55555555, immediate);
    right = ops->binary(lowering, ops->bit_and, width, right, pairs);
    value = ops->binary(lowering, ops->sub, width, value, mir_reg(right));

    MirOperand nibbles = count_mask(lowering, width, 0x33333333, immediate);
    uint32_t left = ops->binary(lowering, ops->bit_and, width, value, nibbles);
    right = ops->binary(lowering, ops->shr, width, value, mir_immediate(2));
    right = ops->binary(lowering, ops->bit_and, width, right, nibbles);
    value = ops->binary(lowering, ops->add, width, left, mir_reg(right));

    right = ops->binary(lowering, ops->shr, width, value, mir_immediate(4));
    value = ops->binary(lowering, ops->add, width, value, mir_reg(right));
    MirOperand bytes = count_mask(lowering, width, 0x0f0f0f0f, immediate);
    value = ops->binary(lowering, ops->bit_and, width, value, bytes);
    MirOperand multiplier = count_mask(lowering, width, 0x01010101, !arm64 && width == 4);
    value = ops->binary(lowering, ops->mul, width, value, multiplier);
    return ops->binary(lowering, ops->shr, width, value, mir_immediate(8 * (width - 1)));
}

uint32_t lower_bits(Lowering *lowering, IrType type) {
    const IrTypeInfo *info = &lowering->compiler->module->types.data[type];
    uint32_t word = 8u * lowering->word_size;
    if (info->kind != IR_KIND_INT) return type == IR_F32 ? 32 : word;
    if (info->bits <= word) return info->bits;
    compile_error(lowering->compiler, lowering->line, "expected a single-word integer");
    return word;
}

void lower_copy(Lowering *lowering, uint32_t destination, uint32_t source) {
    const LowerOps *ops = lowering->ops;
    int opcode = ops->fcopy && mir_class(lowering->machine, destination) == MIR_FLOAT ? ops->fcopy : ops->copy;
    lower_emit(lowering, opcode, lowering->word_size, mir_reg(destination), mir_reg(source));
}

uint32_t lower_extended(Lowering *lowering, IrOperand operand, IrType type, bool sign) {
    const LowerOps *ops = lowering->ops;
    uint32_t bits = lower_bits(lowering, type);
    uint64_t value;
    if (integer_constant(lowering->compiler, operand, &value))
        return ops->word(lowering, ir_extend(value, bits, sign));
    return ops->extend_word(lowering, ops->value(lowering, operand, type), bits, sign);
}

void lower_reg_float(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    IrType type = instruction->type;
    int width = type == IR_F32 ? 4 : 8;
    uint32_t left = lowering->ops->value(lowering, instruction->first, type), result;
    if (instruction->opcode == IR_OP_FNEG) {
        result = lower_new_reg(lowering, MIR_FLOAT);
        lower_emit(lowering, opcode, width, mir_reg(result), mir_reg(left));
    } else {
        uint32_t right = lowering->ops->value(lowering, instruction->second, type);
        result = lower_binary_reg(lowering, opcode, width, left, right);
    }
    set_result(lowering, instruction, result);
}

/* GT and GE exclude unordered operands on both x86 and AArch64.
 * Reverse LT and LE so a NaN on either side still makes them false. */
void lower_float_flags(Lowering *lowering, const IrInstruction *instruction, int opcode) {
    IrType type = instruction->type;
    uint32_t left = lowering->ops->value(lowering, instruction->first, type);
    uint32_t right = lowering->ops->value(lowering, instruction->second, type);
    bool reverse = lower_reverse_float(instruction->opcode);
    lower_emit(lowering, opcode, type == IR_F32 ? 4 : 8,
               mir_reg(reverse ? right : left), mir_reg(reverse ? left : right));
}

uint32_t lower_frame_address(Lowering *lowering, int64_t slot) {
    uint32_t address = lower_new_reg(lowering, MIR_INT);
    lower_emit(lowering, lowering->ops->lea, lowering->word_size, mir_reg(address), mir_memory(MIR_FRAME, slot));
    return address;
}

/* AArch64 and RV64 unpack aggregate arguments and results a whole register at a time. */
uint32_t lower_struct_address(Lowering *lowering, IrType type) {
    TypeLayout layout = lowering->compiler->layouts[type];
    int64_t slot = mir_slot(lowering->machine, layout.size ? round_up(layout.size, 8) : 8, layout.align);
    return lower_frame_address(lowering, slot);
}

int64_t lower_alloca(Lowering *lowering, const IrInstruction *instruction, bool in_entry,
                     DynamicAlloca allocate) {
    const LowerOps *ops = lowering->ops;
    TypeLayout element = lowering->compiler->layouts[instruction->type];
    uint64_t align = instruction->extra ? instruction->extra : element.align, bytes;
    if (!instruction->result || !stack_allocation_size(lowering->compiler, instruction, &bytes)) return 0;

    uint32_t result = lowering->local_registers[instruction->result];
    if (in_entry && bytes && align <= 16) {
        int64_t slot = mir_slot(lowering->machine, bytes, align);
        lower_emit(lowering, ops->lea, lowering->word_size, mir_reg(result), mir_memory(MIR_FRAME, slot));
        return slot;
    }
    uint32_t size = bytes ? ops->word(lowering, bytes) : ops->value(lowering, instruction->first, IR_ISIZE);
    if (!bytes && element.size != 1)
        size = wide_binary_reg(lowering, ops->mul, size, ops->word(lowering, element.size));
    allocate(lowering, result, size, align < 16 ? 16 : align);
    return 0;
}

void lower_memory_arguments(Lowering *lowering, const IrInstruction *instruction, uint32_t arguments[3]) {
    const LowerOps *ops = lowering->ops;
    arguments[0] = ops->value(lowering, instruction->first, IR_PTR);
    arguments[1] = instruction->opcode == IR_OP_MEMSET
                     ? lower_extended(lowering, instruction->second, IR_I8, false)
                     : ops->value(lowering, instruction->second, IR_PTR);
    arguments[2] = ops->value(lowering, instruction->third, IR_ISIZE);
}

/* Match a wrapping range by testing value - low <= high - low at the
 * selector's width. A wide comparison already produces an i1 result. */
void lower_switch(Lowering *lowering, const IrInstruction *instruction,
                  uint32_t word_bits, CaseBranch branch) {
    IrType type = instruction->type;
    uint32_t wide_bits = wide_integer_bits(lowering->compiler, type);
    uint32_t bits = wide_bits ? wide_bits : lower_bits(lowering, type);
    WideReg wide = {0};
    uint32_t selector = 0;
    if (bits > word_bits) word_bits = 64;
    if (wide_bits) wide = wide_value(lowering, instruction->first);
    else if (bits == word_bits) selector = lowering->ops->value(lowering, instruction->first, type);
    else selector = lower_extended(lowering, instruction->first, type, false);

    for (uint32_t index = 0; index < instruction->count; index++) {
        const IrCase *entry = &lowering->function->cases.data[instruction->extra + index];
        int64_t target = mir_pending_block(entry->block);
        if (wide_bits) {
            uint32_t matched = wide_case(lowering, wide, entry, bits);
            branch(lowering, matched, 1, 1, 0, target);
        } else {
            uint64_t low = ir_truncate(entry->low.low, bits);
            uint64_t high = ir_truncate(entry->high.low, bits);
            uint64_t span = ir_truncate(high - low, bits);
            /* Only a range crossing zero needs the subtraction truncated.
             * Otherwise underflow exceeds the span at either width. */
            branch(lowering, selector, high < low ? bits : word_bits, low, span, target);
        }
    }
    lower_jump(lowering, mir_pending_block(instruction->second));
}

/* Write edge inputs to temporaries before assigning any result. This keeps
 * the copies parallel even when two loop phis exchange their values. */
void lower_phi_moves(Lowering *lowering, const PhiMove *moves) {
    for (const PhiMove *move = moves; move; move = move->next)
        lowering->ops->move_phi(lowering, move->result, move->value);
}
