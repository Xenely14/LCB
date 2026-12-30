/* Walk the dominator tree, undoing each block's new expressions on
 * exit. Keys include opcode, type, extra and resolved operands. Compare
 * constants by value because each occurrence can have its own pool slot.
 *
 * Reusing a division or remainder is safe since it already ran on this
 * path. Ordinary loads share a value until a side effect or control-flow
 * join. Keep tlsaddr and alloca out: a call can change the OS thread and
 * every allocation has its own identity. */
#include "optimize.h"

typedef struct {
    IrModule *module;
    IrFunction *function;
    IrOperand *replacements;
    IrInstruction **definitions; /* local -> the instruction that defines it, or NULL */
    const uint32_t *position;    /* block -> its place in the cfg's reverse postorder */
    Arena *arena;                /* scratch, released once the function is optimized */
    Map constants[IR_CONSTANT_COUNT]; /* literal bytes -> first operand with that value */
    Map table;                        /* expression -> available local */
    VECTOR(MapSlot) undo;
    uint32_t memory, next_memory;
    bool changed;
} Gvn;

/* On exit undo everything since this block's mark. */
typedef struct { uint32_t next_child, mark, memory; } Frame;

/* Equal constants may refer to different pool slots. Use the first slot as
 * their identity, preserving floating-point bits and embedded string NULs. */
static IrOperand value_number(Gvn *gvn, IrOperand operand) {
    if (!ir_is_constant(operand)) return operand;
    const IrConstant *constant = ir_constant(gvn->module, operand);
    Map *values = &gvn->constants[constant->kind];
    MapSlot *slot;
    switch (constant->kind) {
    case IR_CONSTANT_INT:
    case IR_CONSTANT_BOOL:
        slot = map_intern(gvn->arena, values, &constant->value, sizeof constant->value);
        break;
    case IR_CONSTANT_FLOAT:
        slot = map_intern(gvn->arena, values, &constant->float_value, sizeof constant->float_value);
        break;
    case IR_CONSTANT_C_STRING:
    case IR_CONSTANT_STR:
        slot = map_intern(gvn->arena, values, constant->text, constant->length);
        break;
    default: {
        uint32_t key[] = {constant->type, constant->index};
        slot = map_intern(gvn->arena, values, key, sizeof key);
        break;
    }
    }
    if (!slot->value) slot->value = operand;
    return slot->value;
}

static MapSlot *expression(Gvn *gvn, const IrInstruction *instruction) {
    IrOperand first = value_number(gvn, instruction->first);
    IrOperand second = value_number(gvn, instruction->second);
    if (ir_is_commutative(instruction->opcode) && first > second) {
        IrOperand swap = first;
        first = second;
        second = swap;
    }
    /* Loads have no third operand. Reuse its key word for the memory version. */
    uint32_t third = instruction->opcode == IR_OP_LOAD ? gvn->memory : value_number(gvn, instruction->third);
    uint32_t key[] = {instruction->opcode, instruction->type, instruction->extra, first, second, third};
    return map_intern(gvn->arena, &gvn->table, key, sizeof key);
}

static void remember(Gvn *gvn, uint32_t block, MapSlot *slot, IrOperand value) {
    /* The entry dominates the whole walk. Its values never need restoring. */
    if (block) VECTOR_PUSH(gvn->arena, gvn->undo, *slot);
    slot->value = value;
}

static void forget_to(Gvn *gvn, uint32_t mark) {
    while (gvn->undo.length > mark) {
        MapSlot *saved = &gvn->undo.data[--gvn->undo.length];
        map_put(gvn->arena, &gvn->table, saved->key, saved->length, saved->value);
    }
}

/* When all inputs compute the same pure expression, the existing phi
 * makes it available in the merged block and its descendants. Require a
 * known definition on every edge. Back edges may still be unvisited. */
static void try_phi_redundancy(Gvn *gvn, uint32_t block, IrInstruction *phi) {
    /* Interned keys remain stable when slots move during table growth. */
    const char *key = NULL;
    MapSlot *slot = NULL;

    if (phi->count < 2) return;
    if (!gvn->definitions) gvn->definitions = ir_definitions(gvn->function, gvn->arena);
    for (uint32_t item = 0; item < phi->count; item++) {
        const IrIncoming *incoming = &gvn->function->incoming.data[phi->extra + item];
        IrInstruction *def;
        IrOperand value;

        if (gvn->position[incoming->block] >= gvn->position[block]) return;
        value = ir_resolve(gvn->replacements, incoming->value);
        if (ir_is_constant(value)) return;
        def = gvn->definitions[value];
        if (!def || !ir_is_pure(def->opcode)) return;
        slot = expression(gvn, def);
        if (key && key != slot->key) return;
        key = slot->key;
    }
    remember(gvn, block, slot, phi->result);
}

/* Return the undo mark for leaving this dominator subtree. */
static uint32_t process_block(Gvn *gvn, uint32_t block) {
    IrBlock *body = &gvn->function->blocks.data[block];
    uint32_t mark = gvn->undo.length, index, operand_index;
    IrOperand *operand;
    const IrInstruction *store = NULL;

    for (index = 0; index < body->instructions.length; index++) {
        IrInstruction *instruction = &body->instructions.data[index];
        if (instruction->opcode == IR_OP_PHI) {
            try_phi_redundancy(gvn, block, instruction);
            continue;
        }
        if (ir_is_terminator(instruction->opcode)) break;
        if (!ir_is_pure(instruction->opcode) &&
            (instruction->opcode != IR_OP_LOAD || (instruction->flags & IR_FLAG_VOLATILE))) {
            gvn->memory = ++gvn->next_memory;
            bool plain = instruction->opcode == IR_OP_STORE && !(instruction->flags & IR_FLAG_VOLATILE);
            store = plain && !ir_is_constant(instruction->first) ? instruction : NULL;
            continue;
        }
        for (operand_index = 0;
             (operand = ir_operand(gvn->function, instruction, operand_index)) != NULL;
             operand_index++)
            *operand = ir_resolve(gvn->replacements, *operand);
        if (!instruction->result) continue;
        /* Forward only locals at the exact same address and type. A symbol
         * constant in place of a local could turn an indirect call into a direct one. */
        MapSlot *slot = expression(gvn, instruction);
        IrOperand value = slot->value;
        if (store && instruction->opcode == IR_OP_LOAD && instruction->type == store->type &&
            instruction->first == ir_resolve(gvn->replacements, store->second))
            value = ir_resolve(gvn->replacements, store->first);
        if (value && value != instruction->result) {
            gvn->replacements[instruction->result] = value;
            instruction->opcode = IR_OP_REMOVED;
            gvn->changed = true;
        } else {
            remember(gvn, block, slot, instruction->result);
        }
    }
    return mark;
}

static void walk_children(Gvn *gvn) {
    IrFunction *function = gvn->function;
    Arena *arena = gvn->arena;
    Cfg cfg;
    Frame *stack;
    uint32_t top = 1;

    cfg_build(&cfg, function, arena);
    cfg_dominators(&cfg, function->blocks.length, arena);
    gvn->position = cfg.position;
    /* Entry (block zero) has already run and cannot contain a phi. */
    stack = arena_alloc(arena, (size_t)function->blocks.length * sizeof *stack);
    stack[0].next_child = cfg.tree[0].child;
    stack[0].memory = gvn->memory;
    while (top) {
        Frame *frame = &stack[top - 1];
        uint32_t child = frame->next_child;
        if (child) {
            frame->next_child = cfg.tree[child].sibling;
            /* With one incoming edge, the dominator is the predecessor.
             * Joins (including loop headers) may have intervening stores. */
            gvn->memory = cfg.first[child + 1] - cfg.first[child] == 1
                              ? frame->memory : ++gvn->next_memory;
            uint32_t mark = process_block(gvn, child);
            stack[top++] = (Frame){cfg.tree[child].child, mark, gvn->memory};
        } else {
            forget_to(gvn, frame->mark);
            top--;
        }
    }
}

bool ir_eliminate_redundant(IrModule *module, IrFunction *function, IrOperand *replacements,
                            Arena *arena) {
    Gvn gvn = {.module = module, .function = function, .replacements = replacements, .arena = arena};
    /* SSA gives each expression a distinct result local. */
    map_reserve(arena, &gvn.table, function->locals.length);
    process_block(&gvn, 0);
    if (function->blocks.length > 1) walk_children(&gvn);
    if (gvn.changed) ir_sweep(function);
    return gvn.changed;
}
