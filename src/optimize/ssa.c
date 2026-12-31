/* Construction of static single assignment form (Cytron et al.):
 * phi instructions go to the dominance frontiers of the assignments, then a walk
 * over the dominator tree gives every assignment its own name. */
#include <string.h>

#include "optimize.h"

typedef VECTOR(uint32_t) List;

/* What a variable was before an assignment, to restore it on the way back. */
typedef struct {
    uint32_t variable;
    IrOperand value;
} Previous;

/* A block on the path of the walk over the dominator tree. */
typedef struct {
    uint32_t next_child; /* 0 when there are no more: the entry is nobody's child */
    uint32_t undo_length;
} Visit;

typedef struct {
    IrModule *module;
    IrFunction *function;
    Arena *arena;
    Cfg cfg;
    uint32_t local_count;  /* locals before renaming */
    uint8_t *variable;     /* locals that need new names */
    IrOperand *current;    /* variable -> its value at this point of the walk */
    uint32_t *first_input, *next_input; /* phi inputs by predecessor, one-based */
    VECTOR(Previous) undo;
} Ssa;

/* The entry block must have no predecessors: phi cannot be there. */
static void separate_entry(Ssa *ssa) {
    IrFunction *function = ssa->function;
    uint32_t index, count = function->blocks.length;
    uint32_t *new_index;
    IrBlock entry = {0};
    IrInstruction jump = {0};

    if (ir_entry_runs_once(function)) return;
    new_index = arena_alloc(ssa->arena, (size_t)count * sizeof *new_index);
    for (index = 0; index < count; index++) new_index[index] = index + 1;
    ir_renumber_blocks(function, new_index);

    entry.name = "start";
    jump.opcode = IR_OP_JMP;
    jump.second = 1;
    jump.line = entry.line = function->blocks.data[0].line;
    VECTOR_PUSH(&ssa->module->arena, entry.instructions, jump);
    VECTOR_PUSH(&ssa->module->arena, function->blocks, entry);
    memmove(function->blocks.data + 1, function->blocks.data, count * sizeof entry);
    function->blocks.data[0] = entry;
}

/* ---------------- alloca -> local ---------------- */

/* Whether this operand is the address in a plain load or store of the type. */
static bool is_access(const IrInstruction *instruction, uint32_t index, IrType type) {
    if (instruction->type != type || (instruction->flags & IR_FLAG_VOLATILE)) return false;
    return (instruction->opcode == IR_OP_LOAD && index == 0) ||
           (instruction->opcode == IR_OP_STORE && index == 1);
}

/* A variable in memory whose address is only used to load and store it becomes
 * an ordinary local under the same name: store and load turn into copies. */
static void promote_allocas(Ssa *ssa, IrType *stored) {
    IrFunction *function = ssa->function;
    uint32_t block, index, operand_index;
    IrOperand *operand;

    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            for (operand_index = 0;
                 (operand = ir_operand(function, instruction, operand_index)) != NULL;
                 operand_index++)
                if (!ir_is_constant(*operand) && stored[*operand] &&
                    !is_access(instruction, operand_index, stored[*operand]))
                    stored[*operand] = IR_VOID;
        }
    for (block = 0; block < function->blocks.length; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            IrOperand address = instruction->opcode == IR_OP_LOAD    ? instruction->first
                                : instruction->opcode == IR_OP_STORE ? instruction->second
                                                                     : IR_NONE;
            if (instruction->opcode == IR_OP_ALLOCA && stored[instruction->result]) {
                function->locals.data[instruction->result].type = stored[instruction->result];
                ssa->variable[instruction->result] = 1;
                instruction->opcode = IR_OP_REMOVED;
            } else if (address && !ir_is_constant(address) && stored[address]) {
                if (instruction->opcode == IR_OP_STORE) instruction->result = address;
                instruction->opcode = IR_OP_COPY;
                instruction->second = IR_NONE;
                instruction->extra = 0;
            }
        }
    ir_sweep(function);
}

/* Collect scalar alloca candidates while counting assignments. Reassigned
 * pointers need SSA versions but their storage must stay in memory. */
static void find_variables(Ssa *ssa) {
    const IrFunction *function = ssa->function;
    uint32_t *assignments = arena_alloc(ssa->arena, (size_t)ssa->local_count * sizeof *assignments);
    IrType *stored = NULL;
    uint32_t block, index;

    if (function->environment) assignments[function->environment]++;
    for (index = 0; index < function->parameters.length; index++)
        assignments[function->parameters.data[index].local]++;
    for (block = 0; block < function->blocks.length; block++) {
        const IrBlock *body = &function->blocks.data[block];
        for (index = 0; index < body->instructions.length; index++) {
            const IrInstruction *instruction = &body->instructions.data[index];
            assignments[instruction->result]++;
            if (instruction->opcode == IR_OP_ALLOCA && !instruction->first &&
                ir_type_is_scalar(ssa->module, instruction->type)) {
                if (!stored)
                    stored = arena_alloc(ssa->arena, (size_t)ssa->local_count * sizeof *stored);
                stored[instruction->result] = instruction->type;
            }
        }
    }
    for (index = 1; index < ssa->local_count; index++) {
        if (assignments[index] <= 1) continue;
        ssa->variable[index] = 1;
        if (stored) stored[index] = IR_VOID;
    }
    if (stored) promote_allocas(ssa, stored);
}

/* ---------------- phi placement ---------------- */

/* The blocks where the dominance of each block ends: paths meet there. */
static List *dominance_frontiers(Ssa *ssa) {
    const Cfg *cfg = &ssa->cfg;
    List *frontiers =
        arena_alloc(ssa->arena, (size_t)ssa->function->blocks.length * sizeof *frontiers);
    uint32_t index, edge;
    for (index = 0; index < cfg->order_length; index++) {
        uint32_t block = cfg->order[index];
        if (cfg->first[block + 1] - cfg->first[block] < 2) continue;
        for (edge = cfg->first[block]; edge < cfg->first[block + 1]; edge++) {
            uint32_t runner = cfg->predecessors[edge];
            for (; runner != cfg->tree[block].parent; runner = cfg->tree[runner].parent) {
                List *frontier = &frontiers[runner];
                /* A previous predecessor already covered the rest of this path. */
                if (frontier->length && frontier->data[frontier->length - 1] == block) break;
                VECTOR_PUSH(ssa->arena, *frontier, block);
            }
        }
    }
    return frontiers;
}

/* For every block, the variables that need a phi there. */
static List *place_phis(Ssa *ssa) {
    const IrFunction *function = ssa->function;
    uint32_t block_count = function->blocks.length, block, index, variable;
    List *frontiers = dominance_frontiers(ssa);
    List *phis = arena_alloc(ssa->arena, (size_t)block_count * sizeof *phis);
    List *assigned = arena_alloc(ssa->arena, (size_t)ssa->local_count * sizeof *assigned);
    uint32_t *has_phi = arena_alloc(ssa->arena, (size_t)block_count * sizeof *has_phi);
    uint32_t *listed = arena_alloc(ssa->arena, (size_t)block_count * sizeof *listed);

    for (block = 0; block < block_count; block++)
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrOperand result = function->blocks.data[block].instructions.data[index].result;
            if (ssa->variable[result]) VECTOR_PUSH(ssa->arena, assigned[result], block);
        }
    for (variable = 1; variable < ssa->local_count; variable++) {
        List *work = &assigned[variable];
        while (work->length) {
            const List *frontier = &frontiers[work->data[--work->length]];
            for (index = 0; index < frontier->length; index++) {
                block = frontier->data[index];
                if (has_phi[block] == variable) continue;
                has_phi[block] = variable;
                VECTOR_PUSH(ssa->arena, phis[block], variable);
                if (listed[block] == variable) continue;
                listed[block] = variable;
                VECTOR_PUSH(ssa->arena, *work, block);
            }
        }
    }
    return phis;
}

static bool is_variable(const Ssa *ssa, IrOperand operand) {
    return !ir_is_constant(operand) && operand < ssa->local_count && ssa->variable[operand];
}

/* A return block cannot pass a value on. With a shared error exit, merging
 * every inlined temporary here would create a quadratic number of inputs.
 * Reuse current for block stamps until initial_values starts renaming. */
static void prune_exit_phis(Ssa *ssa, uint32_t block, List *phis) {
    IrBlock *body = &ssa->function->blocks.data[block];
    if (ir_successor_count(ir_terminator(body))) return;
    for (uint32_t i = 0; i < body->instructions.length; i++) {
        IrInstruction *instruction = &body->instructions.data[i];
        if (instruction->opcode == IR_OP_PHI) continue; /* reads occur on incoming edges */
        IrOperand *operand;
        for (uint32_t j = 0; (operand = ir_operand(ssa->function, instruction, j)); j++)
            if (is_variable(ssa, *operand)) ssa->current[*operand] = block + 1;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < phis->length; i++) {
        uint32_t variable = phis->data[i];
        if (ssa->current[variable] == block + 1) phis->data[kept++] = variable;
    }
    phis->length = kept;
}

/* Puts the new phi instructions at the start of their blocks. Their result and
 * incoming values name the variable until renaming gets to them. */
static void insert_phis(Ssa *ssa) {
    IrFunction *function = ssa->function;
    Arena *arena = &ssa->module->arena;
    List *phis = place_phis(ssa);
    uint32_t block, index, edge;

    for (block = 0; block < function->blocks.length; block++) {
        IrBlock *body = &function->blocks.data[block];
        VECTOR(IrInstruction) instructions = {0};
        if (phis[block].length) prune_exit_phis(ssa, block, &phis[block]);
        if (!phis[block].length) continue;
        for (index = 0; index < phis[block].length; index++) {
            IrInstruction phi = {0};
            phi.opcode = IR_OP_PHI;
            phi.result = phis[block].data[index];
            phi.type = function->locals.data[phi.result].type;
            phi.line = body->line;
            phi.extra = function->incoming.length;
            for (edge = ssa->cfg.first[block]; edge < ssa->cfg.first[block + 1]; edge++) {
                IrIncoming incoming = {ssa->cfg.predecessors[edge], phi.result};
                VECTOR_PUSH(arena, function->incoming, incoming);
            }
            phi.count = function->incoming.length - phi.extra;
            VECTOR_PUSH(arena, instructions, phi);
        }
        for (index = 0; index < body->instructions.length; index++)
            VECTOR_PUSH(arena, instructions, body->instructions.data[index]);
        body->instructions.data = instructions.data;
        body->instructions.length = instructions.length;
        body->instructions.capacity = instructions.capacity;
    }
}

/* ---------------- renaming ---------------- */

/* Each assignment gets its own local index. */
static uint32_t new_version(Ssa *ssa, uint32_t variable) {
    IrLocal local = ssa->function->locals.data[variable];
    Previous previous = {variable, ssa->current[variable]};

    VECTOR_PUSH(&ssa->module->arena, ssa->function->locals, local);
    VECTOR_PUSH(ssa->arena, ssa->undo, previous);
    return ssa->current[variable] = ssa->function->locals.length - 1;
}

/* A predecessor supplies each phi value. Index those uses once instead of
 * scanning every input again on every edge into a large join. */
static void index_phi_inputs(Ssa *ssa) {
    const IrFunction *function = ssa->function;
    if (!function->incoming.length) return;
    ssa->first_input =
        arena_alloc(ssa->arena, (size_t)function->blocks.length * sizeof *ssa->first_input);
    ssa->next_input =
        arena_alloc(ssa->arena, (size_t)function->incoming.length * sizeof *ssa->next_input);
    for (uint32_t block = 0; block < function->blocks.length; block++) {
        const IrBlock *body = &function->blocks.data[block];
        for (uint32_t i = 0; i < body->instructions.length; i++) {
            const IrInstruction *phi = &body->instructions.data[i];
            if (phi->opcode != IR_OP_PHI) break;
            for (uint32_t j = phi->extra; j < phi->extra + phi->count; j++) {
                const IrIncoming *input = &function->incoming.data[j];
                if (!is_variable(ssa, input->value)) continue;
                ssa->next_input[j] = ssa->first_input[input->block];
                ssa->first_input[input->block] = j + 1;
            }
        }
    }
}

static void rename_block(Ssa *ssa, uint32_t block) {
    IrFunction *function = ssa->function;
    IrBlock *body = &function->blocks.data[block];
    uint32_t index, operand_index;
    IrOperand *operand;

    for (index = 0; index < body->instructions.length; index++) {
        IrInstruction *instruction = &body->instructions.data[index];
        if (instruction->opcode != IR_OP_PHI) /* phi values belong to the predecessors */
            for (operand_index = 0;
                 (operand = ir_operand(function, instruction, operand_index)) != NULL;
                 operand_index++)
                if (is_variable(ssa, *operand)) *operand = ssa->current[*operand];
        if (is_variable(ssa, instruction->result))
            instruction->result = new_version(ssa, instruction->result);
    }
    if (!ssa->first_input) return;
    for (uint32_t i = ssa->first_input[block]; i; i = ssa->next_input[i - 1]) {
        IrIncoming *input = &function->incoming.data[i - 1];
        input->value = ssa->current[input->value];
    }
}

/* Parameters start as themselves, other variables as zero: reading a variable
 * before it is assigned gives an undefined value, so any will do. */
static void initial_values(Ssa *ssa) {
    const IrFunction *function = ssa->function;
    uint32_t index;
    for (index = 1; index < ssa->local_count; index++)
        if (ssa->variable[index])
            ssa->current[index] =
                ir_zero_constant(ssa->module, function->locals.data[index].type);
    if (function->environment)
        ssa->current[function->environment] = function->environment;
    for (index = 0; index < function->parameters.length; index++)
        ssa->current[function->parameters.data[index].local] =
            function->parameters.data[index].local;
}

/* Renames along the dominator tree, so that each block sees the assignments of
 * the blocks above it. */
static void rename_all(Ssa *ssa) {
    const DomNode *tree = ssa->cfg.tree;
    uint32_t depth = 0;
    Visit *path = arena_alloc(ssa->arena, (size_t)ssa->function->blocks.length * sizeof *path);
    index_phi_inputs(ssa);
    initial_values(ssa);
    path[depth++].next_child = tree[0].child;
    rename_block(ssa, 0);
    while (depth) {
        Visit *visit = &path[depth - 1];
        uint32_t child = visit->next_child;
        if (child) {
            visit->next_child = tree[child].sibling;
            path[depth].next_child = tree[child].child;
            path[depth++].undo_length = ssa->undo.length;
            rename_block(ssa, child);
        } else {
            while (ssa->undo.length > visit->undo_length) {
                Previous previous = ssa->undo.data[--ssa->undo.length];
                ssa->current[previous.variable] = previous.value;
            }
            depth--;
        }
    }
}

void ssa_build(IrModule *module, IrFunction *function, Arena *arena) {
    Ssa ssa = {.module = module, .function = function, .arena = arena};
    size_t count = function->locals.length;
    ssa.local_count = function->locals.length;
    ssa.variable = arena_alloc(arena, count);
    separate_entry(&ssa);
    find_variables(&ssa);
    if (!memchr(ssa.variable, 1, count)) return;
    cfg_build(&ssa.cfg, function, arena);
    ssa.current = arena_alloc(arena, count * sizeof *ssa.current);
    cfg_dominators(&ssa.cfg, function->blocks.length, arena);
    insert_phis(&ssa);
    rename_all(&ssa);
}
