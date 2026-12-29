/* Shared by the passes of the optimizer. All of them work on the IR itself. */
#ifndef OPTIMIZE_H
#define OPTIMIZE_H

#include "ir/ir.h"

/* Marks an instruction as deleted until ir_sweep() takes it out of its block. */
#define IR_OP_REMOVED IR_OP_COUNT

/* An inlined entry alloca belongs to the caller's fixed frame. */
#define IR_FLAG_INLINE_SLOT 16u

static inline void ir_insert_before_terminator(Arena *arena, IrBlock *target, IrInstruction item) {
    IrInstruction last = *ir_terminator(target);
    *ir_terminator(target) = item;
    VECTOR_PUSH(arena, target->instructions, last);
}

void ir_sweep(IrFunction *function);

/* The definition table remains valid while a pass marks instructions removed
 * without moving them. Rebuild it after changing the block layout. */
IrInstruction **ir_definitions(const IrFunction *function, Arena *arena);

static inline IrOperand ir_resolve(const IrOperand *replacements, IrOperand operand) {
    while (operand && !ir_is_constant(operand) && replacements[operand])
        operand = replacements[operand];
    return operand;
}

/* Arithmetic through casts and pointer offsets depend only on their operands. */
static inline bool ir_is_pure(uint16_t opcode) {
    return opcode <= IR_OP_BITCAST || (opcode >= IR_OP_FIELDPTR && opcode <= IR_OP_PTRADD);
}

/* ---------------- inlining (inline.c) ---------------- */

/* Plan eligible calls before expanding bodies needed by roots and their callees. */
void ir_inline(IrModule *module, const bool *roots, bool interposable_exports, IrError *error);

/* ---------------- loop invariant code motion (licm.c) ---------------- */

/* Hoists what it safely can out of every loop that has a single block
 * dominating it from outside (see licm.c for exactly which loops qualify).
 * arena is scratch space, released once the function is optimized; the
 * instructions themselves are moved within module's own arena. */
bool ir_hoist_invariants(IrModule *module, IrFunction *function, Arena *arena);

/* ---------------- redundant computations (gvn.c) ---------------- */

/* Replaces a pure instruction with an earlier one computing the same value,
 * when that earlier one dominates it (see gvn.c for exactly which opcodes and
 * operands count as "the same"). replacements is the optimizer's own local ->
 * value map, the same one simplify_instructions uses; arena is scratch space,
 * released once the function is optimized. */
bool ir_eliminate_redundant(IrModule *module, IrFunction *function, IrOperand *replacements,
                            Arena *arena);

/* ---------------- control flow (cfg.c) ---------------- */

/* Block zero is the root and doubles as the end of each child list. */
typedef struct { uint32_t parent, child, sibling; } DomNode;

/* Predecessors and optional dominator tree, valid until the blocks change. */
typedef struct {
    uint8_t *live; /* blocks still reachable after folding branches */
    uint32_t *order; /* reachable blocks, each one after its dominator (reverse postorder) */
    uint32_t order_length;
    uint32_t *position; /* block -> its place in order */
    /* the predecessors of b are predecessors[first[b]] .. predecessors[first[b + 1] - 1] */
    uint32_t *first, *predecessors;
    DomNode *tree; /* populated by cfg_dominators */
} Cfg;

void cfg_build(Cfg *cfg, const IrFunction *function, Arena *arena);
void cfg_dominators(Cfg *cfg, uint32_t block_count, Arena *arena);

/* If blocks were merged, owner gives each removed block its surviving head. */
void cfg_remove_blocks(IrFunction *function, const uint8_t *keep, const uint32_t *owner, Arena *arena);

/* Drop phi inputs as branches fold, then remove unreachable blocks. */
bool cfg_revisit(Cfg *cfg, IrFunction *function, uint32_t block);
void cfg_clean(IrFunction *function, Arena *arena);

/* ---------------- static single assignment (ssa.c) ---------------- */

/* Makes every local assigned exactly once, adding phi instructions where paths
 * meet. Local variables made with alloca become plain locals when possible. */
void ssa_build(IrModule *module, IrFunction *function, Arena *arena);

/* ---------------- simplification (fold.c) ---------------- */

/* The value of an instruction when it is known without executing it, otherwise
 * IR_NONE. May also turn the instruction into a cheaper one, or, for a chain
 * of the same associative opcode, fold its constants together in place:
 * definitions maps a local to the instruction defining it (NULL entries
 * allowed; pass NULL itself to skip this). A pointer width of 0 keeps the
 * module suitable for any target. */
IrOperand fold_instruction(IrModule *module, IrFunction *function,
                           IrInstruction *const *definitions, IrInstruction *instruction,
                           uint32_t pointer_bits);

/* Whether swapping the two operands of opcode leaves its result unchanged. */
bool ir_is_commutative(int opcode);

#endif
