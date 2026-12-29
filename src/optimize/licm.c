/* Collect a natural loop by walking predecessors from a latch back
 * to its dominating header. Hoist invariant computations to a single
 * preheader. When creating one, merge the outside inputs of each header
 * phi there and leave the in-loop inputs on the header. */
#include <stdlib.h>

#include "optimize.h"

typedef struct {
    IrModule *module;
    IrFunction *function;
    Arena *arena; /* scratch, released once the function is optimized */
    Cfg cfg;
    uint8_t *in_loop, *defined_in_loop;
    VECTOR(uint32_t) body; /* current loop in reverse postorder */
    uint32_t *tin, *tout;
} Licm;

/* Division and remainder may trap on a path that skips the loop body. */
static bool is_movable(uint16_t opcode) {
    return ir_is_pure(opcode) && (opcode < IR_OP_SDIV || opcode > IR_OP_UREM);
}

/* Number the dominator tree on entry and exit. Parent and sibling links
 * let the walk return from deep subtrees without recursion or a stack. */
static void prepare_loops(Licm *licm) {
    IrFunction *function = licm->function;
    uint32_t count = function->blocks.length, block = 0, time = 0;
    cfg_build(&licm->cfg, function, licm->arena);
    cfg_dominators(&licm->cfg, count, licm->arena);
    const DomNode *tree = licm->cfg.tree;
    licm->tin = arena_alloc(licm->arena, (size_t)count * sizeof *licm->tin);
    licm->tout = arena_alloc(licm->arena, (size_t)count * sizeof *licm->tout);
    licm->in_loop = arena_alloc(licm->arena, count);
    licm->defined_in_loop = arena_alloc(licm->arena, function->locals.length);
    licm->body.length = 0;
    for (;;) {
        licm->tin[block] = time++;
        if (tree[block].child) {
            block = tree[block].child;
            continue;
        }
        for (;;) {
            licm->tout[block] = time;
            if (!block) return;
            if (tree[block].sibling) break;
            block = tree[block].parent;
        }
        block = tree[block].sibling;
    }
}

/* A predecessor dominated by the header closes a back edge. */
static bool is_latch(const Licm *licm, uint32_t header, uint32_t predecessor) {
    return licm->tin[header] <= licm->tin[predecessor] &&
           licm->tout[predecessor] <= licm->tout[header];
}

/* Moves instruction to the end of target, right before its terminator. */
static void move_to(Arena *arena, IrBlock *target, IrInstruction instruction) {
    IrInstruction last = *ir_terminator(target);
    target->instructions.data[target->instructions.length - 1] = instruction;
    VECTOR_PUSH(arena, target->instructions, last);
}

static int compare_position(const void *a, const void *b) {
    uint32_t left = *(const uint32_t *)a, right = *(const uint32_t *)b;
    return (left > right) - (left < right);
}

static void mark_block(Licm *licm, uint32_t block) {
    if (licm->in_loop[block]) return;
    licm->in_loop[block] = 1;
    VECTOR_PUSH(licm->arena, licm->body, licm->cfg.position[block]);
}

static void mark_definitions(Licm *licm, uint8_t mark) {
    for (uint32_t i = 0; i < licm->body.length; i++) {
        uint32_t block = licm->body.data[i];
        const IrBlock *body = &licm->function->blocks.data[block];
        if (!mark) licm->in_loop[block] = 0;
        for (uint32_t j = 0; j < body->instructions.length; j++) {
            IrOperand result = body->instructions.data[j].result;
            if (result) licm->defined_in_loop[result] = mark;
        }
    }
}

static void compute_loop_body(Licm *licm, uint32_t header) {
    const Cfg *cfg = &licm->cfg;
    uint32_t edge, i;
    /* Only clear the previous loop. Many small loops share these arrays. */
    mark_definitions(licm, 0);
    licm->body.length = 0;
    mark_block(licm, header);
    for (edge = cfg->first[header]; edge < cfg->first[header + 1]; edge++) {
        uint32_t pred = cfg->predecessors[edge];
        if (is_latch(licm, header, pred)) mark_block(licm, pred);
    }

    /* Walk backwards from all latches, stopping at the header (index 0).
     * Restore reverse postorder so dependent expressions move in one pass. */
    for (i = 1; i < licm->body.length; i++) {
        uint32_t block = cfg->order[licm->body.data[i]];
        for (edge = cfg->first[block]; edge < cfg->first[block + 1]; edge++)
            mark_block(licm, cfg->predecessors[edge]);
    }
    if (licm->body.length > 1)
        qsort(licm->body.data, licm->body.length, sizeof *licm->body.data, compare_position);
    for (i = 0; i < licm->body.length; i++)
        licm->body.data[i] = cfg->order[licm->body.data[i]];
    mark_definitions(licm, 1);
}

/* A dry run checks whether creating a new preheader would pay off. */
static bool scan_hoistable(Licm *licm, bool dry_run, uint32_t preheader) {
    IrFunction *function = licm->function;
    uint32_t body_index, block, instruction_index;
    bool changed = false;

    for (body_index = 0; body_index < licm->body.length; body_index++) {
        IrBlock *body;
        block = licm->body.data[body_index];
        body = &function->blocks.data[block];
        for (instruction_index = 0; instruction_index < body->instructions.length;
             instruction_index++) {
            IrInstruction *instruction = &body->instructions.data[instruction_index];
            uint32_t operand_index;
            IrOperand *operand;
            bool available = true;
            if (!is_movable(instruction->opcode)) continue;
            for (operand_index = 0;
                 (operand = ir_operand(function, instruction, operand_index)) != NULL;
                 operand_index++)
                if (*operand && !ir_is_constant(*operand) && licm->defined_in_loop[*operand]) {
                    available = false;
                    break;
                }
            if (!available) continue;
            if (dry_run) return true;
            licm->defined_in_loop[instruction->result] = 0; /* now defined at the preheader */
            move_to(&licm->module->arena, &function->blocks.data[preheader], *instruction);
            instruction->opcode = IR_OP_REMOVED;
            changed = true;
        }
    }
    return changed;
}

/* Update every edge, including repeated destinations in a switch. */
static void redirect(IrFunction *function, uint32_t predecessor, uint32_t from, uint32_t to) {
    IrInstruction *terminator = ir_terminator(&function->blocks.data[predecessor]);
    uint32_t index;
    switch (terminator->opcode) {
    case IR_OP_JMP:
        if (terminator->second == from) terminator->second = to;
        break;
    case IR_OP_BR:
        if (terminator->second == from) terminator->second = to;
        if (terminator->third == from) terminator->third = to;
        break;
    case IR_OP_SWITCH:
        if (terminator->second == from) terminator->second = to;
        for (index = 0; index < terminator->count; index++)
            if (function->cases.data[terminator->extra + index].block == from)
                function->cases.data[terminator->extra + index].block = to;
        break;
    default:
        break;
    }
}

static void insert_preheader(Licm *licm, uint32_t header) {
    IrFunction *function = licm->function;
    const Cfg *cfg = &licm->cfg;
    uint32_t new_block, edge, instruction_index;
    {
        IrBlock new_preheader = {0};
        new_preheader.name = function->blocks.data[header].name;
        new_preheader.line = function->blocks.data[header].line;
        new_preheader.defined = true;
        new_block = function->blocks.length;
        VECTOR_PUSH(&licm->module->arena, function->blocks, new_preheader);
    }

    for (edge = cfg->first[header]; edge < cfg->first[header + 1]; edge++) {
        uint32_t predecessor = cfg->predecessors[edge];
        if (licm->in_loop[predecessor]) continue;
        redirect(function, predecessor, header, new_block);
    }

    for (instruction_index = 0; instruction_index < function->blocks.data[header].instructions.length;
         instruction_index++) {
        IrInstruction *phi = &function->blocks.data[header].instructions.data[instruction_index];
        VECTOR(IrIncoming) outside_entries = {0}, inside_entries = {0};
        uint32_t old_extra, old_count, k, merge_local, new_entry_start;
        IrIncoming new_entry;
        if (phi->opcode != IR_OP_PHI) break;
        old_extra = phi->extra;
        old_count = phi->count;
        for (k = 0; k < old_count; k++) {
            IrIncoming entry = function->incoming.data[old_extra + k];
            if (licm->in_loop[entry.block])
                VECTOR_PUSH(licm->arena, inside_entries, entry);
            else
                VECTOR_PUSH(licm->arena, outside_entries, entry);
        }

        merge_local = outside_entries.data[0].value; /* reused when they all agree */
        for (k = 1; k < outside_entries.length; k++)
            if (outside_entries.data[k].value != merge_local) break;
        if (k < outside_entries.length) { /* they do not all agree: a real merge is needed */
            IrLocal local = {0};
            IrInstruction merge = {0};
            local.type = phi->type;
            local.line = phi->line;
            local.name = function->locals.data[phi->result].name;
            VECTOR_PUSH(&licm->module->arena, function->locals, local);
            merge_local = function->locals.length - 1;
            merge.opcode = IR_OP_PHI;
            merge.result = merge_local;
            merge.type = phi->type;
            merge.line = phi->line;
            merge.extra = function->incoming.length;
            for (k = 0; k < outside_entries.length; k++)
                VECTOR_PUSH(&licm->module->arena, function->incoming, outside_entries.data[k]);
            merge.count = function->incoming.length - merge.extra;
            VECTOR_PUSH(&licm->module->arena, function->blocks.data[new_block].instructions, merge);
        }

        new_entry.block = new_block;
        new_entry.value = merge_local;
        new_entry_start = function->incoming.length;
        VECTOR_PUSH(&licm->module->arena, function->incoming, new_entry);
        for (k = 0; k < inside_entries.length; k++)
            VECTOR_PUSH(&licm->module->arena, function->incoming, inside_entries.data[k]);
        phi = &function->blocks.data[header].instructions.data[instruction_index]; /* may have moved */
        phi->extra = new_entry_start;
        phi->count = 1 + inside_entries.length;
    }

    { /* the new block jumps straight to header, after whatever phis it just got */
        IrInstruction jmp = {0};
        jmp.opcode = IR_OP_JMP;
        jmp.second = header;
        jmp.line = function->blocks.data[new_block].line;
        VECTOR_PUSH(&licm->module->arena, function->blocks.data[new_block].instructions, jmp);
    }
}

/* A header occurs once in cfg->order. During insertion, new blocks and
 * their phi results stay outside this snapshot. Only existing header phis
 * reference them. Rebuild the graph and marks once before moving code. */
static bool visit_loops(Licm *licm, bool insert) {
    const Cfg *cfg = &licm->cfg;
    bool changed = false;
    for (uint32_t i = 0; i < cfg->order_length; i++) {
        uint32_t header = cfg->order[i], outside = 0, preheader = 0;
        bool has_latch = false;
        for (uint32_t e = cfg->first[header]; e < cfg->first[header + 1]; e++) {
            uint32_t pred = cfg->predecessors[e];
            if (is_latch(licm, header, pred)) has_latch = true;
            else {
                preheader = pred;
                outside++;
            }
        }
        if (!has_latch || (insert ? outside < 2 : outside != 1)) continue;
        compute_loop_body(licm, header);
        if (!scan_hoistable(licm, insert, preheader)) continue;
        if (insert) insert_preheader(licm, header);
        changed = true;
    }
    return changed;
}

bool ir_hoist_invariants(IrModule *module, IrFunction *function, Arena *arena) {
    Licm licm = {.module = module, .function = function, .arena = arena};
    if (function->blocks.length < 2) return false;
    prepare_loops(&licm);
    bool inserted = visit_loops(&licm, true);
    if (inserted) prepare_loops(&licm);
    bool moved = visit_loops(&licm, false);
    if (moved) ir_sweep(function);
    return moved || inserted;
}
