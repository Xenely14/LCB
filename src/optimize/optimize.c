/* The optimizer: SSA construction, then simplification until nothing changes,
 * then removal of what is not used. */
#include <string.h>

#include "optimize.h"

typedef struct {
    IrModule *module;
    IrFunction *function;
    Arena arena;              /* everything temporary for one function */
    IrOperand *replacements;  /* local -> the value to use instead of it, or IR_NONE */
    uint32_t pointer_bits;
} Optimizer;

/* Addresses of symbols and strings stay in their locals: they are computed once,
 * and a call through such a local stays an indirect call. */
static bool can_replace_with(const IrModule *module, IrOperand value) {
    int kind;
    if (!ir_is_constant(value)) return true;
    kind = ir_constant(module, value)->kind;
    return kind == IR_CONSTANT_INT || kind == IR_CONSTANT_BOOL || kind == IR_CONSTANT_FLOAT ||
           kind == IR_CONSTANT_NULL;
}

/* A branch with a known outcome becomes a jump. */
static bool simplify_branch(const Optimizer *optimizer, IrInstruction *instruction,
                            const Cfg *cfg, uint32_t block) {
    const IrFunction *function = optimizer->function;
    const IrConstant *constant;
    uint32_t target, index;

    if (instruction->opcode == IR_OP_BR && instruction->second == instruction->third) {
        target = instruction->second;
    } else if ((instruction->opcode == IR_OP_BR || instruction->opcode == IR_OP_SWITCH) &&
               ir_is_constant(instruction->first)) {
        constant = ir_constant(optimizer->module, instruction->first);
        if (constant->kind != IR_CONSTANT_BOOL && constant->kind != IR_CONSTANT_INT) return false;
        if (instruction->opcode == IR_OP_BR) {
            target = constant->value.low ? instruction->second : instruction->third;
        } else { /* lo <= value <= hi, wrapping at the width of the type */
            uint32_t bits = instruction->type == IR_ISIZE ? optimizer->pointer_bits
                : optimizer->module->types.data[instruction->type].bits;
            if (!bits || bits > 128) return false;
            target = instruction->second;
            for (index = 0; index < instruction->count; index++) {
                const IrCase *switch_case = &function->cases.data[instruction->extra + index];
                Int128 offset = int128_truncate(int128_subtract(constant->value, switch_case->low), bits);
                if (int128_compare(offset, ir_case_span(switch_case, bits)) <= 0) {
                    target = switch_case->block;
                    break;
                }
            }
        }
    } else if (instruction->opcode == IR_OP_BR && block && cfg->first[block + 1] == cfg->first[block] + 1) {
        /* The sole incoming edge fixes the value of the same SSA condition. */
        uint32_t from = cfg->predecessors[cfg->first[block]];
        const IrInstruction *prev = ir_terminator(&function->blocks.data[from]);
        if (prev->opcode != IR_OP_BR || prev->first != instruction->first || prev->second == prev->third)
            return false;
        target = prev->second == block ? instruction->second : instruction->third;
    } else {
        return false;
    }
    instruction->opcode = IR_OP_JMP;
    instruction->type = IR_VOID;
    instruction->first = instruction->third = IR_NONE;
    instruction->second = target;
    instruction->count = 0;
    return true;
}

IrInstruction **ir_definitions(const IrFunction *function, Arena *arena) {
    IrInstruction **definitions =
        arena_alloc(arena, (size_t)function->locals.length * sizeof *definitions);
    uint32_t block, index;

    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            if (instruction->result) definitions[instruction->result] = instruction;
        }
    return definitions;
}

static bool simplify_instructions(Optimizer *optimizer) {
    IrFunction *function = optimizer->function;
    IrInstruction **definitions = ir_definitions(function, &optimizer->arena);
    uint32_t block, index, operand_index;
    IrOperand *operand;
    bool changed = false;

    Cfg cfg = { .order_length = 1 };
    bool folded = false;
    if (function->blocks.length > 1) cfg_build(&cfg, function, &optimizer->arena);
    for (uint32_t order = 0; order < cfg.order_length; order++) {
        block = order ? cfg.order[order] : 0;
        if (folded && !cfg_revisit(&cfg, function, block)) continue;
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            IrOperand value;
            for (operand_index = 0;
                 (operand = ir_operand(function, instruction, operand_index)) != NULL;
                 operand_index++)
                *operand = ir_resolve(optimizer->replacements, *operand);
            if (simplify_branch(optimizer, instruction, &cfg, block)) {
                folded = changed = true;
                continue;
            }
            if (!instruction->result) continue;
            value = fold_instruction(optimizer->module, function, definitions, instruction, optimizer->pointer_bits);
            value = ir_resolve(optimizer->replacements, value);
            if (!value || value == instruction->result ||
                !can_replace_with(optimizer->module, value))
                continue;
            optimizer->replacements[instruction->result] = value;
            instruction->opcode = IR_OP_REMOVED;
            changed = true;
        }
    }
    ir_sweep(function);
    if (folded) cfg_clean(function, &optimizer->arena);
    return changed;
}

static uint32_t *count_predecessors(Optimizer *optimizer) {
    IrFunction *function = optimizer->function;
    uint32_t *predecessors = arena_alloc(
        &optimizer->arena, (size_t)function->blocks.length * sizeof *predecessors);
    uint32_t index, edge;
    for (index = 0; index < function->blocks.length; index++) {
        const IrInstruction *end = ir_terminator(&function->blocks.data[index]);
        for (edge = 0; edge < ir_successor_count(end); edge++)
            predecessors[ir_successor(function, end, edge)]++;
    }
    return predecessors;
}

/* Collapse chains of unconditional jumps. A reachable chain starts at entry
 * or at a block that cannot be swallowed by its predecessor. */
static bool merge_blocks(Optimizer *optimizer) {
    IrFunction *function = optimizer->function;
    uint32_t count = function->blocks.length;
    if (count == 1) return false;
    uint32_t *predecessors = count_predecessors(optimizer);
    uint8_t *keep = arena_alloc(&optimizer->arena, count);
    bool changed = false;
    memset(keep, 1, count);
    for (uint32_t block = 0; block < count; block++) {
        const IrInstruction *end = ir_terminator(&function->blocks.data[block]);
        if (end->opcode == IR_OP_JMP && end->second && predecessors[end->second] == 1) {
            keep[end->second] = 0;
            changed = true;
        }
    }
    if (!changed) return false;

    /* Each member of a chain maps to the new index of its head. */
    uint32_t *position = predecessors, kept = 0;
    for (uint32_t block = 0; block < count; block++) {
        if (!keep[block]) continue;
        position[block] = kept++;
        IrBlock *body = &function->blocks.data[block];
        while (ir_terminator(body)->opcode == IR_OP_JMP) {
            uint32_t target = ir_terminator(body)->second;
            if (keep[target]) break;
            position[target] = position[block];
            const IrBlock *next = &function->blocks.data[target];
            body->instructions.length--;
            for (uint32_t index = 0; index < next->instructions.length; index++) {
                IrInstruction instruction = next->instructions.data[index];
                if (instruction.opcode == IR_OP_PHI) {
                    instruction.opcode = IR_OP_COPY;
                    instruction.first = function->incoming.data[instruction.extra].value;
                    instruction.extra = instruction.count = 0;
                }
                VECTOR_PUSH(&optimizer->module->arena, body->instructions, instruction);
            }
        }
    }
    for (uint32_t block = 0; block < count; block++)
        if (keep[block]) function->blocks.data[position[block]] = function->blocks.data[block];
    function->blocks.length = kept;
    ir_renumber_blocks(function, position);
    return true;
}

/* Convert a conditional scalar update with one cheap arithmetic instruction.
 * The join has only the branch and its update block as incoming edges. */
static bool convert_conditional_updates(Optimizer *optimizer, const uint32_t *predecessors) {
    IrFunction *function = optimizer->function;
    Arena *arena = &optimizer->module->arena;
    uint32_t index;
    bool changed = false;

    for (index = 0; index < function->blocks.length; index++) {
        IrBlock *block = &function->blocks.data[index];
        IrInstruction *branch = &block->instructions.data[block->instructions.length - 1];
        unsigned arm_index;
        if (branch->opcode != IR_OP_BR) continue;
        for (arm_index = 0; arm_index < 2; arm_index++) {
            uint32_t arm = arm_index ? branch->third : branch->second;
            uint32_t join = arm_index ? branch->second : branch->third;
            const IrBlock *update = &function->blocks.data[arm];
            IrBlock *after = &function->blocks.data[join];
            const IrInstruction *arithmetic = update->instructions.data;
            IrInstruction *phi = after->instructions.data;
            const IrIncoming *inputs;
            IrOperand updated, unchanged, predicate;
            IrInstruction jump = {.opcode = IR_OP_JMP, .second = join, .line = branch->line};

            if (!arm || !join || arm == index || join == index || arm == join ||
                predecessors[arm] != 1 || predecessors[join] != 2 || update->instructions.length != 2 ||
                arithmetic[1].opcode != IR_OP_JMP || arithmetic[1].second != join ||
                (arithmetic->opcode != IR_OP_ADD && arithmetic->opcode != IR_OP_SUB) || !arithmetic->result ||
                optimizer->module->types.data[arithmetic->type].bits > 64 ||
                phi->opcode != IR_OP_PHI || phi->count != 2 || after->instructions.length < 2 ||
                phi[1].opcode == IR_OP_PHI)
                continue;

            inputs = function->incoming.data + phi->extra;
            if (inputs[0].block == arm && inputs[1].block == index) {
                updated = inputs[0].value;
                unchanged = inputs[1].value;
            } else if (inputs[1].block == arm && inputs[0].block == index) {
                updated = inputs[1].value;
                unchanged = inputs[0].value;
            } else {
                continue;
            }
            if (updated != arithmetic->result) continue;

            predicate = branch->first;
            *branch = *arithmetic;
            VECTOR_PUSH(arena, block->instructions, jump);
            phi->opcode = IR_OP_SELECT;
            phi->first = predicate;
            phi->second = arm_index ? unchanged : updated;
            phi->third = arm_index ? updated : unchanged;
            phi->extra = phi->count = 0;
            changed = true;
            break;
        }
    }
    return changed;
}

static IrOperand rotate_value(const IrOperand *values, uint32_t count, IrOperand value) {
    return value < count && values[value] ? values[value] : value;
}

static IrOperand duplicate_local(Optimizer *optimizer, IrOperand source) {
    Arena *arena = &optimizer->module->arena;
    IrFunction *function = optimizer->function;
    IrLocal local = function->locals.data[source];
    IrOperand result = function->locals.length;
    VECTOR_PUSH(arena, function->locals, local);
    return result;
}

static bool cheap_arm(const Optimizer *optimizer, const IrBlock *arm) {
    const IrInstruction *first = arm->instructions.data;
    if (arm->instructions.length == 1) return true;
    return arm->instructions.length == 2 && first->result &&
           (first->opcode == IR_OP_ADD || first->opcode == IR_OP_SUB) &&
           optimizer->module->types.data[first->type].bits <= 64;
}

/* A branch whose arms only choose values can select them before the join.
 * Keep other predecessors of the join, including a loop's entry edge. */
static bool convert_conditional_pairs(Optimizer *optimizer, uint32_t *predecessors) {
    IrFunction *function = optimizer->function;
    Arena *arena = &optimizer->module->arena;
    bool changed = false;
    for (uint32_t index = 0; index < function->blocks.length; index++) {
        IrBlock *block = &function->blocks.data[index];
        IrInstruction branch = *ir_terminator(block);
        if (branch.opcode != IR_OP_BR || !branch.second || !branch.third ||
            branch.second == branch.third || predecessors[branch.second] != 1 || predecessors[branch.third] != 1)
            continue;
        const IrBlock *yes = &function->blocks.data[branch.second], *no = &function->blocks.data[branch.third];
        const IrInstruction *yes_end = ir_terminator(yes), *no_end = ir_terminator(no);
        uint32_t join = yes_end->second;
        if (yes_end->opcode != IR_OP_JMP || no_end->opcode != IR_OP_JMP || join != no_end->second ||
            !join || join == index || join == branch.second || join == branch.third ||
            yes->instructions.length + no->instructions.length > 3 || !cheap_arm(optimizer, yes) || !cheap_arm(optimizer, no))
            continue;

        IrBlock *after = &function->blocks.data[join];
        uint32_t count = 0, inputs[2][2];
        while (count < after->instructions.length && after->instructions.data[count].opcode == IR_OP_PHI) {
            IrInstruction *phi = &after->instructions.data[count];
            if (count == 2 || optimizer->module->types.data[phi->type].bits > 64) break;
            uint32_t a = phi->count, b = phi->count;
            for (uint32_t input = 0; input < phi->count; input++) {
                uint32_t from = function->incoming.data[phi->extra + input].block;
                if (from == branch.second) a = input;
                if (from == branch.third) b = input;
            }
            if (a == phi->count || b == phi->count) break;
            inputs[count][0] = a;
            inputs[count++][1] = b;
        }
        if (!count || count == after->instructions.length || after->instructions.data[count].opcode == IR_OP_PHI)
            continue;

        block->instructions.length--;
        if (yes->instructions.length == 2) VECTOR_PUSH(arena, block->instructions, yes->instructions.data[0]);
        if (no->instructions.length == 2) VECTOR_PUSH(arena, block->instructions, no->instructions.data[0]);
        for (uint32_t item = 0; item < count; item++) {
            IrInstruction *phi = &after->instructions.data[item];
            IrIncoming *entries = function->incoming.data + phi->extra;
            uint32_t a = inputs[item][0], b = inputs[item][1];
            IrInstruction select = {.opcode = IR_OP_SELECT, .type = phi->type, .line = branch.line,
                                    .result = duplicate_local(optimizer, phi->result),
                                    .first = branch.first, .second = entries[a].value, .third = entries[b].value};
            VECTOR_PUSH(arena, block->instructions, select);
            entries[a] = (IrIncoming){index, select.result};
            entries[b] = entries[--phi->count];
        }
        VECTOR_PUSH(arena, block->instructions, *yes_end);
        predecessors[branch.second] = predecessors[branch.third] = 0;
        predecessors[join]--;
        changed = true;
    }
    return changed;
}

/* The old header guards entry and handles the exit, preserving its phi values
 * for users after the loop. The body tests the next values on its back edge.
 * If the body reads the original comparison, it always sees the entry value,
 * which equals the comparison on any edge that enters the body again. */
static void rotate_loop(Optimizer *optimizer, IrOperand *current, IrOperand *next,
                        uint32_t locals, uint32_t head, uint32_t latch, uint32_t phis,
                        uint16_t predicate) {
    Arena *arena = &optimizer->module->arena;
    IrFunction *function = optimizer->function;
    IrBlock *header = &function->blocks.data[head];
    IrBlock *body = &function->blocks.data[latch];
    const IrInstruction *header_code = header->instructions.data;
    uint32_t length = body->instructions.length + phis + 1, index;
    IrInstruction *code = arena_alloc(arena, (size_t)length * sizeof *code);
    IrInstruction test = header_code[phis];
    IrInstruction branch = {.opcode = IR_OP_BR, .second = latch, .third = head,
                            .line = header_code[phis + 1].line};
    IrOperand symbol_base = IR_NONE, base = IR_NONE;

    for (index = 0; index < phis; index++)
        current[header_code[index].result] = duplicate_local(optimizer, header_code[index].result);
    for (index = 0; index < phis; index++) {
        IrInstruction phi = header_code[index];
        IrIncoming *old = function->incoming.data + phi.extra;
        IrIncoming *back = old[0].block == latch ? old : old + 1;
        IrIncoming from_head = {head, phi.result};
        back->value = rotate_value(current, locals, back->value);
        next[phi.result] = back->value;
        phi.result = current[phi.result];
        phi.extra = function->incoming.length;
        IrIncoming from_latch = {latch, back->value};
        VECTOR_PUSH(arena, function->incoming, from_head);
        VECTOR_PUSH(arena, function->incoming, from_latch);
        code[index] = phi;
    }

    memcpy(code + phis, body->instructions.data,
           (size_t)(body->instructions.length - 1) * sizeof *code);
    for (index = phis; index < length - 2; index++) {
        IrInstruction *instruction = &code[index];
        IrOperand *operand;
        uint32_t item;
        for (item = 0; (operand = ir_operand(function, instruction, item)); item++)
            *operand = rotate_value(current, locals, *operand);
        if ((instruction->opcode != IR_OP_PTRADD && instruction->opcode != IR_OP_ELEMPTR) ||
            ir_is_constant(instruction->second)) continue;
        if (!base && instruction->result) {
            const IrSymbol *symbol = ir_symbol_operand(optimizer->module, instruction->first);
            if (symbol && symbol->kind == IR_SYMBOL_DATA &&
                !(symbol->flags & (IR_SYMBOL_EXTERN | IR_SYMBOL_TLS | IR_SYMBOL_EXPORT | IR_SYMBOL_DLLEXPORT))) {
                symbol_base = instruction->first;
                base = duplicate_local(optimizer, instruction->result);
            }
        }
        if (base && instruction->first == symbol_base) instruction->first = base;
    }
    test.opcode = predicate;
    test.result = duplicate_local(optimizer, test.result);
    test.first = rotate_value(next, locals, test.first);
    test.second = rotate_value(next, locals, test.second);
    code[length - 2] = test;
    branch.first = test.result;
    code[length - 1] = branch;
    body->instructions.data = code;
    body->instructions.length = body->instructions.capacity = length;
    for (index = 0; index < phis; index++)
        current[header_code[index].result] = next[header_code[index].result] = IR_NONE;
    if (base) {
        /* Keep one static array base live across the loop instead of
         * materializing its address alongside every indexed access. */
        IrInstruction copy = {.opcode = IR_OP_COPY, .type = IR_PTR, .result = base,
                              .first = symbol_base, .line = test.line};
        VECTOR_PUSH(arena, header->instructions, branch);
        IrInstruction *guard = header->instructions.data + phis;
        memmove(guard + 1, guard, 2 * sizeof *guard);
        *guard = copy;
    }
}

static void rotate_simple_loops(Optimizer *optimizer, uint32_t *predecessors) {
    static const uint16_t opposite[] = {
        IR_OP_NE, IR_OP_EQ, IR_OP_SGE, IR_OP_SGT, IR_OP_SLE, IR_OP_SLT,
        IR_OP_UGE, IR_OP_UGT, IR_OP_ULE, IR_OP_ULT
    };
    IrFunction *function = optimizer->function;
    uint32_t head, locals = function->locals.length;
    IrOperand *current = NULL, *next = NULL;
    for (head = 1; head < function->blocks.length; head++) {
        const IrBlock *header = &function->blocks.data[head];
        uint32_t length = header->instructions.length, phis, arm;
        const IrInstruction *test, *branch;
        if (predecessors[head] != 2 || length < 3) continue;
        phis = length - 2;
        test = &header->instructions.data[phis];
        branch = test + 1;
        if (test->opcode < IR_OP_EQ || test->opcode > IR_OP_UGE ||
            optimizer->module->types.data[test->type].bits > 64 ||
            branch->opcode != IR_OP_BR || branch->first != test->result)
            continue;
        for (uint32_t index = 0; index < phis; index++) {
            const IrInstruction *phi = &header->instructions.data[index];
            if (phi->opcode != IR_OP_PHI || phi->count != 2) {
                phis = 0;
                break;
            }
        }
        if (!phis) continue;
        for (arm = 0; arm < 2; arm++) {
            uint32_t latch = arm ? branch->third : branch->second;
            const IrBlock *body = &function->blocks.data[latch];
            const IrInstruction *end = ir_terminator(body);
            uint16_t predicate = arm ? opposite[test->opcode - IR_OP_EQ] : test->opcode;
            if (!latch || head == latch || predecessors[latch] != 1 ||
                body->instructions.data[0].opcode == IR_OP_PHI ||
                body->instructions.length < 2 || end->opcode != IR_OP_JMP || end->second != head)
                continue;
            if (!current) {
                current = arena_alloc(&optimizer->arena, (size_t)locals * sizeof *current);
                next = arena_alloc(&optimizer->arena, (size_t)locals * sizeof *next);
            }
            rotate_loop(optimizer, current, next, locals, head, latch, phis, predicate);
            predecessors[latch]++;
            break;
        }
    }
}

/* ---------------- dead code ---------------- */

/* Whether the instruction does something besides computing its result. */
static bool has_effect(const IrInstruction *instruction) {
    int opcode = instruction->opcode;
    if (opcode == IR_OP_LOAD) return (instruction->flags & IR_FLAG_VOLATILE) != 0;
    return ir_is_terminator(instruction->opcode) ||
           (opcode >= IR_OP_STORE && opcode <= IR_OP_MEMSET) ||
           (opcode >= IR_OP_ATOMIC_LOAD && opcode <= IR_OP_ASM);
}

/* Keeps what has an effect and everything that such instructions read. */
static uint32_t *remove_dead(Optimizer *optimizer) {
    IrFunction *function = optimizer->function;
    size_t count = function->locals.length;
    IrInstruction **definitions = arena_alloc(&optimizer->arena, count * sizeof(IrInstruction *));
    uint32_t *live = arena_alloc(&optimizer->arena, count * sizeof *live);
    VECTOR(IrInstruction *) work = {0};
    uint32_t block, index, operand_index;
    IrOperand *operand;

    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            definitions[instruction->result] = instruction;
            if (has_effect(instruction)) {
                if (instruction->result) live[instruction->result] = 1;
                VECTOR_PUSH(&optimizer->arena, work, instruction);
            }
        }
    while (work.length) {
        IrInstruction *instruction = work.data[--work.length];
        for (operand_index = 0;
             (operand = ir_operand(function, instruction, operand_index)) != NULL;
             operand_index++) {
            if (!*operand || ir_is_constant(*operand) || live[*operand]) continue;
            live[*operand] = 1;
            if (definitions[*operand])
                VECTOR_PUSH(&optimizer->arena, work, definitions[*operand]);
        }
    }
    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            if (!live[instruction->result] && !has_effect(instruction)) {
                instruction->opcode = IR_OP_REMOVED;
            } else if (instruction->opcode == IR_OP_ALLOCA && (instruction->flags & IR_FLAG_INLINE_SLOT)) {
                /* After SSA and promotion, each surviving slot has a unique
                 * result. Reserve it once, even if the call was in a loop. */
                instruction->flags = 0;
                if (block) {
                    ir_insert_before_terminator(&optimizer->module->arena, &function->blocks.data[0],
                                                *instruction);
                    instruction->opcode = IR_OP_REMOVED;
                }
            }
        }
    ir_sweep(function);
    return live;
}

typedef struct {
    IrModule *module;
    bool *used;
    uint32_t *order, count;
} LiveFunctions;

static void require_function(LiveFunctions *live, const IrSymbol *symbol) {
    if (!symbol || symbol->kind != IR_SYMBOL_FUNCTION || (symbol->flags & IR_SYMBOL_EXTERN)) return;
    uint32_t index = (uint32_t)(symbol - live->module->symbols.data);
    if (!live->used[index]) live->order[live->count++] = index;
    live->used[index] = true;
}

static void visit_initializer(LiveFunctions *live, const IrInitializer *initializer) {
    if (initializer->kind == IR_INITIALIZER_VALUE)
        require_function(live, ir_symbol_operand(live->module, initializer->value));
    for (uint32_t index = 0; index < initializer->items.length; index++)
        visit_initializer(live, &initializer->items.data[index]);
}

/* The live set doubles as a renumbering table. Only follow references that
 * survive inlining, branch folding and removal of unused instructions. */
static void compact_locals(Optimizer *optimizer, LiveFunctions *live, uint32_t *new_index) {
    IrFunction *function = optimizer->function;
    size_t count = function->locals.length;
    uint32_t block, index, operand_index, kept = 1;
    IrOperand *operand;

    new_index[function->environment] = 1;
    for (index = 0; index < function->parameters.length; index++)
        new_index[function->parameters.data[index].local] = 1;
    new_index[IR_NONE] = IR_NONE;
    for (index = 1; index < count; index++) {
        if (!new_index[index]) continue;
        new_index[index] = kept;
        function->locals.data[kept++] = function->locals.data[index];
    }
    function->locals.length = kept;

    function->environment = new_index[function->environment];
    for (index = 0; index < function->parameters.length; index++)
        function->parameters.data[index].local =
            new_index[function->parameters.data[index].local];
    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            instruction->result = new_index[instruction->result];
            for (operand_index = 0; (operand = ir_operand(function, instruction, operand_index)); operand_index++) {
                if (ir_is_constant(*operand)) require_function(live, ir_symbol_operand(live->module, *operand));
                else *operand = new_index[*operand];
            }
        }
}

static void optimize_function(LiveFunctions *live, IrFunction *function, uint32_t pointer_bits, Arena *arena) {
    IrModule *module = live->module;
    Optimizer optimizer = {.module = module, .function = function, .pointer_bits = pointer_bits};
    bool changed = true;

    cfg_clean(function, &optimizer.arena);
    ssa_build(module, function, &optimizer.arena);
    uint32_t capacity = function->locals.length;
    optimizer.replacements = arena_alloc(arena, (size_t)capacity * sizeof *optimizer.replacements);
    while (changed) {
        /* Only the replacements survive a round. Drop old CFGs and value tables. */
        arena_free(&optimizer.arena);
        changed = simplify_instructions(&optimizer);
        changed |= merge_blocks(&optimizer);
        changed |= ir_hoist_invariants(module, function, &optimizer.arena);
        /* A loop preheader can introduce new phi results. */
        while (function->locals.length > capacity)
            optimizer.replacements = arena_grow(arena, optimizer.replacements, capacity,
                                                &capacity, sizeof *optimizer.replacements);
        changed |= ir_eliminate_redundant(module, function, optimizer.replacements, &optimizer.arena);
    }
    if (function->blocks.length >= 3) {
        uint32_t *predecessors = count_predecessors(&optimizer);
        if (convert_conditional_updates(&optimizer, predecessors)) {
            cfg_clean(function, &optimizer.arena);
            merge_blocks(&optimizer);
            predecessors = count_predecessors(&optimizer);
        }
        if (convert_conditional_pairs(&optimizer, predecessors)) {
            cfg_clean(function, &optimizer.arena);
            merge_blocks(&optimizer);
            predecessors = count_predecessors(&optimizer);
        }
        rotate_simple_loops(&optimizer, predecessors);
    }
    uint32_t *kept = remove_dead(&optimizer);
    compact_locals(&optimizer, live, kept);
    function->flags |= IR_FUNCTION_OPTIMIZED;
    arena_free(&optimizer.arena);
}

static int optimize_module(IrModule *module, uint32_t pointer_bits, bool interposable_exports, IrError *error) {
    Arena arena = {0};
    uint32_t count = module->symbols.length;
    LiveFunctions live = {.module = module};
    live.used = arena_alloc(&arena, count * sizeof *live.used);
    live.order = arena_alloc(&arena, (size_t)count * sizeof *live.order);
    memset(error, 0, sizeof *error);
    for (uint32_t index = 0; index < count; index++) {
        const IrSymbol *symbol = &module->symbols.data[index];
        if (ir_symbol_exported(symbol) || symbol->section) require_function(&live, symbol);
        if (symbol->kind == IR_SYMBOL_DATA && symbol->initializer) visit_initializer(&live, symbol->initializer);
    }
    ir_inline(module, live.used, interposable_exports, error);
    if (!error->message[0]) {
        for (uint32_t index = 0; index < live.count; index++)
            optimize_function(&live, module->symbols.data[live.order[index]].function, pointer_bits, &arena);
        for (uint32_t index = 0; index < count; index++) {
            IrSymbol *symbol = &module->symbols.data[index];
            if (live.used[index] || symbol->kind != IR_SYMBOL_FUNCTION || (symbol->flags & IR_SYMBOL_EXTERN))
                continue;
            symbol->flags |= IR_SYMBOL_EXTERN;
            /* A declaration cannot use the internal fast convention. */
            if (symbol->function->calling_convention == IR_CONVENTION_FAST)
                symbol->function->calling_convention = IR_CONVENTION_C;
        }
    }
    arena_free(&arena);
    return !error->message[0];
}

int ir_optimize(IrModule *module, IrError *error) {
    return optimize_module(module, 0, false, error);
}

int ir_optimize_for_target(IrModule *module, IrTarget target, IrError *error) {
    return optimize_module(module, ir_target_pointer_bits(target), false, error);
}

int ir_optimize_for_elf_shared(IrModule *module, IrTarget target, IrError *error) {
    return optimize_module(module, ir_target_pointer_bits(target), true, error);
}
