/* Control flow of a function: reachability, predecessors and dominators. */
#include "optimize.h"

#define UNSET UINT32_MAX

void ir_sweep(IrFunction *function) {
    uint32_t block_index, index, kept;
    for (block_index = 0; block_index < function->blocks.length; block_index++) {
        IrBlock *block = &function->blocks.data[block_index];
        for (index = kept = 0; index < block->instructions.length; index++)
            if (block->instructions.data[index].opcode != IR_OP_REMOVED)
                block->instructions.data[kept++] = block->instructions.data[index];
        block->instructions.length = kept;
    }
}

/* Depth first, without recursion: a block is placed after all blocks behind it. */
static void order_blocks(Cfg *cfg, const IrFunction *function, Arena *arena) {
    uint32_t count = function->blocks.length, depth = 0, free_place = count;
    uint32_t *stack = arena_alloc(arena, (size_t)count * sizeof *stack);
    uint32_t *next = arena_alloc(arena, (size_t)count * sizeof *next); /* successor to visit */
    uint8_t *visited = arena_alloc(arena, count);

    cfg->order = arena_alloc(arena, (size_t)count * sizeof *cfg->order);
    stack[depth++] = 0;
    visited[0] = 1;
    while (depth) {
        uint32_t block = stack[depth - 1];
        const IrInstruction *end = ir_terminator(&function->blocks.data[block]);
        if (next[block] < ir_successor_count(end)) {
            uint32_t successor = ir_successor(function, end, next[block]++);
            if (!visited[successor]) {
                visited[successor] = 1;
                stack[depth++] = successor;
            }
        } else {
            cfg->order[--free_place] = block;
            depth--;
        }
    }
    cfg->order += free_place;
    cfg->order_length = count - free_place;
    cfg->live = visited;
}

/* Cooper, Harvey and Kennedy, "A Simple, Fast Dominance Algorithm". */
void cfg_dominators(Cfg *cfg, uint32_t block_count, Arena *arena) {
    uint32_t index, edge;
    bool changed = true;

    DomNode *tree = arena_alloc(arena, (size_t)block_count * sizeof *tree);
    cfg->tree = tree;
    for (index = 0; index < block_count; index++) tree[index].parent = UNSET;
    tree[0].parent = 0;
    while (changed) {
        changed = false;
        for (index = 1; index < cfg->order_length; index++) {
            uint32_t block = cfg->order[index], dominator = UNSET;
            for (edge = cfg->first[block]; edge < cfg->first[block + 1]; edge++) {
                uint32_t other = cfg->predecessors[edge];
                if (tree[other].parent == UNSET) continue;
                if (dominator == UNSET) dominator = other;
                while (dominator != other) { /* walk both up to the common dominator */
                    while (cfg->position[dominator] > cfg->position[other])
                        dominator = tree[dominator].parent;
                    while (cfg->position[other] > cfg->position[dominator])
                        other = tree[other].parent;
                }
            }
            changed |= tree[block].parent != dominator;
            tree[block].parent = dominator;
        }
    }
    for (index = cfg->order_length; index > 1; index--) {
        uint32_t block = cfg->order[index - 1], parent = tree[block].parent;
        tree[block].sibling = tree[parent].child;
        tree[parent].child = block;
    }
}

void cfg_build(Cfg *cfg, const IrFunction *function, Arena *arena) {
    order_blocks(cfg, function, arena);
    cfg->position = arena_alloc(arena, (size_t)function->blocks.length * sizeof *cfg->position);
    for (uint32_t index = 0; index < cfg->order_length; index++) cfg->position[cfg->order[index]] = index;
    IrPredecessors inputs = ir_predecessors(arena, function, cfg->order, cfg->order_length);
    cfg->first = inputs.first;
    cfg->predecessors = inputs.list;
    cfg->tree = NULL;
}

void cfg_remove_blocks(IrFunction *function, const uint8_t *keep, const uint32_t *owner, Arena *arena) {
    uint32_t index, kept = 0;
    uint32_t *new_index =
        arena_alloc(arena, (size_t)function->blocks.length * sizeof *new_index);
    for (index = 0; index < function->blocks.length; index++) {
        if (!keep[index]) continue;
        new_index[index] = kept;
        function->blocks.data[kept++] = function->blocks.data[index];
    }
    if (owner)
        for (index = 0; index < function->blocks.length; index++)
            if (!keep[index]) new_index[index] = new_index[owner[index]];
    function->blocks.length = kept;
    ir_renumber_blocks(function, new_index);
}

/* An existing edge can only disappear if its source becomes unreachable
 * or its branch folds to a jump to another block. */
static bool edge_survives(const Cfg *cfg, const IrFunction *function, uint32_t from, uint32_t to) {
    const IrInstruction *end = ir_terminator(&function->blocks.data[from]);
    return cfg->live[from] && (end->opcode != IR_OP_JMP || end->second == to);
}

static void trim_inputs(const Cfg *cfg, IrFunction *function, uint32_t block) {
    IrBlock *body = &function->blocks.data[block];
    for (uint32_t index = 0; index < body->instructions.length; index++) {
        IrInstruction *phi = &body->instructions.data[index];
        if (phi->opcode != IR_OP_PHI) break;
        IrIncoming *inputs = &function->incoming.data[phi->extra];
        uint32_t kept = 0;
        for (uint32_t item = 0; item < phi->count; item++) {
            uint32_t from = inputs[item].block;
            if (edge_survives(cfg, function, from, block)) inputs[kept++] = inputs[item];
        }
        phi->count = kept;
    }
}

/* During a forward sweep keep unvisited predecessors, including back edges.
 * The final reachability walk will catch any disconnected cycles. */
bool cfg_revisit(Cfg *cfg, IrFunction *function, uint32_t block) {
    for (uint32_t edge = cfg->first[block]; edge < cfg->first[block + 1]; edge++) {
        if (edge_survives(cfg, function, cfg->predecessors[edge], block)) {
            trim_inputs(cfg, function, block);
            return true;
        }
    }
    cfg->live[block] = 0;
    return false;
}

void cfg_clean(IrFunction *function, Arena *arena) {
    if (function->blocks.length == 1) return;
    Cfg cfg;
    order_blocks(&cfg, function, arena);
    for (uint32_t index = 0; index < cfg.order_length; index++)
        trim_inputs(&cfg, function, cfg.order[index]);
    if (cfg.order_length != function->blocks.length)
        cfg_remove_blocks(function, cfg.live, NULL, arena);
}
