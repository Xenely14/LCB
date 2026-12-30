/* Graph coloring register allocation (Chaitin-Briggs).
 *
 * 1. Liveness: which registers are still needed after each instruction.
 * 2. Interference graph: registers live at the same time cannot share one.
 * 3. Coalescing: "a = b" disappears if a and b can live in one register.
 * 4. Coloring. Whoever gets no color moves to the stack frame (accesses become
 *    loads and stores), and everything repeats. */
#include <stdlib.h>
#include <string.h>

#include "codegen.h"
#include "ir/heap.h"

#define EXPLICIT_REGISTERS 4
#define MAX_OPERANDS (EXPLICIT_REGISTERS + MIR_PHYSICAL_COUNT)

typedef VECTOR(uint32_t) RegisterList;

typedef struct {
    uint32_t destination, source;
} Move;

/* One sparse row per register. Each slot covers 64 lower-numbered neighbors. */
typedef struct {
    uint64_t key, mask;
} EdgeGroup;

typedef struct {
    EdgeGroup *slots;
    size_t capacity, count;
} Edges;

typedef struct {
    MirFunction *function;
    const MirTarget *target;
    Arena arena;             /* everything temporary, lives for one round */
    uint32_t register_count;
    uint32_t colors[2]; /* allocatable registers per class */
    Edges edges;
    RegisterList *neighbors; /* neighbors of a virtual register */
    RegisterList *constraints; /* high-degree neighbors of long lists, on demand */
    uint32_t *seen; /* neighbor marks used during coalescing and compaction */
    uint32_t *degree;
    uint32_t *alias; /* what it was merged into */
    uint32_t *color;
    double *cost; /* cost of moving to memory */
    int64_t *slot; /* stack offset by representative, zero for registers */
    VECTOR(Move) moves;
} Allocator;

/* ---------------- what an instruction reads and writes ---------------- */

static bool tracked(const Allocator *allocator, uint32_t reg) {
    if (!mir_is_reg(reg)) return false;
    if (reg >= MIR_PHYSICAL_COUNT) return true;
    return (allocator->target->allocatable[reg >= MIR_FIRST_FLOAT] >> (reg % MIR_CLASS_SIZE)) & 1;
}

static char operand_role(const MirOpcodeInfo *info, const MirOperand *operand, int index) {
    if (operand->kind == MIR_MEMORY) return 'u';
    if (operand->kind != MIR_REG) return 0;
    return index == 0 && operand->index != MIR_NO_REG ? 'd' : info->roles[index];
}

static void operands(const Allocator *allocator, const MirInstruction *instruction, uint32_t *uses,
                     int *use_count, uint32_t *definitions, int *definition_count) {
    const MirOpcodeInfo *opcode_info = &allocator->target->opcode_table[instruction->opcode];
    uint32_t reg;
    int operand_index;
    *use_count = *definition_count = 0;
    for (operand_index = 0; operand_index < 2; operand_index++) {
        const MirOperand *operand = &instruction->operands[operand_index];
        char role = operand_role(opcode_info, operand, operand_index);
        if (!role) continue;
        if (tracked(allocator, operand->reg)) {
            if (role != 'd') uses[(*use_count)++] = operand->reg;
            if (role != 'u') definitions[(*definition_count)++] = operand->reg;
        }
        if (tracked(allocator, operand->index)) uses[(*use_count)++] = operand->index;
    }
    if (!instruction->implicit_uses && !instruction->implicit_definitions) return;
    for (reg = 0; reg < MIR_PHYSICAL_COUNT; reg++) {
        if ((instruction->implicit_uses >> reg & 1) && tracked(allocator, reg))
            uses[(*use_count)++] = reg;
        if ((instruction->implicit_definitions >> reg & 1) && tracked(allocator, reg))
            definitions[(*definition_count)++] = reg;
    }
}

static bool is_copy(const Allocator *allocator, const MirInstruction *instruction) {
    return allocator->target->opcode_table[instruction->opcode].is_copy &&
           instruction->operands[0].kind == MIR_REG && instruction->operands[1].kind == MIR_REG;
}

/* ---------------- liveness ---------------- */

/* Sorted, duplicate-free list of live registers. */
typedef RegisterList RegSet;

static uint32_t regset_lower_bound(const RegSet *set, uint32_t reg) {
    uint32_t low = 0, high = set->length;
    while (low < high) {
        uint32_t mid = low + (high - low) / 2;
        if (set->data[mid] < reg)
            low = mid + 1;
        else
            high = mid;
    }
    return low;
}

static void regset_add(Arena *arena, RegSet *set, uint32_t reg) {
    uint32_t index = regset_lower_bound(set, reg);
    if (index < set->length && set->data[index] == reg) return;
    VECTOR_PUSH(arena, *set, reg);
    if (index + 1 < set->length) {
        memmove(&set->data[index + 1], &set->data[index],
                (size_t)(set->length - 1 - index) * sizeof *set->data);
        set->data[index] = reg;
    }
}

static void regset_del(RegSet *set, uint32_t reg) {
    uint32_t index = regset_lower_bound(set, reg);
    if (index == set->length || set->data[index] != reg) return;
    memmove(&set->data[index], &set->data[index + 1],
            (size_t)(set->length - 1 - index) * sizeof *set->data);
    set->length--;
}

static void scan_block(Allocator *allocator, const MirBlock *block, RegSet *live, double weight);

/* Live sets only grow. After the first pass, revisit a block's instructions
 * only when a successor needs another register from it. */
static RegSet *liveness(Allocator *allocator) {
    Arena *arena = &allocator->arena;
    uint32_t count = allocator->function->blocks.length;
    RegSet *live_in = arena_alloc(arena, (size_t)count * sizeof *live_in);
    RegSet *live_out = arena_alloc(arena, (size_t)count * sizeof *live_out);
    bool first = true, changed;

    do {
        changed = false;
        for (uint32_t block = count; block-- > 0;) {
            const MirBlock *body = &allocator->function->blocks.data[block];
            RegSet *input = &live_in[block], *output = &live_out[block];
            uint32_t old_in = input->length, old_out = output->length;
            for (uint32_t edge = 0; edge < body->successors.length; edge++) {
                const RegSet *next = &live_in[body->successors.data[edge]];
                for (uint32_t index = 0; index < next->length; index++)
                    regset_add(arena, output, next->data[index]);
            }
            if (!first && output->length == old_out) continue;
            input->length = 0;
            for (uint32_t index = 0; index < output->length; index++)
                VECTOR_PUSH(arena, *input, output->data[index]);
            scan_block(allocator, body, input, 0);
            changed |= input->length > old_in;
        }
        first = false;
    } while (changed);
    return live_out;
}

/* ---------------- graph ---------------- */

static EdgeGroup *edge_slot(EdgeGroup *slots, size_t capacity, uint64_t key) {
    size_t index = (size_t)((key * 0x9E3779B97F4A7C15u) >> 32) & (capacity - 1);
    while (slots[index].key && slots[index].key != key) index = (index + 1) & (capacity - 1);
    return &slots[index];
}

/* Return whether the pair was present before a possible insertion. */
static bool has_edge(Allocator *allocator, uint32_t first, uint32_t second, bool insert) {
    Edges *edges = &allocator->edges;
    uint32_t high = first > second ? first : second;
    uint32_t low = first > second ? second : first;
    uint64_t key = (uint64_t)high << 32 | (low / 64);
    uint64_t bit = MIR_BIT(low % 64);
    if (insert && (edges->count + 1) * 3 > edges->capacity * 2) {
        size_t capacity = edges->capacity ? edges->capacity * 2 : 32;
        EdgeGroup *slots = arena_alloc(&allocator->arena, capacity * sizeof *slots);
        for (size_t index = 0; index < edges->capacity; index++) {
            EdgeGroup group = edges->slots[index];
            if (group.key) *edge_slot(slots, capacity, group.key) = group;
        }
        edges->slots = slots;
        edges->capacity = capacity;
    }
    if (!edges->capacity) return false;
    EdgeGroup *slot = edge_slot(edges->slots, edges->capacity, key);
    if (slot->mask & bit) return true;
    if (!insert) return false;
    if (!slot->key) edges->count++;
    slot->key = key;
    slot->mask |= bit;
    return false;
}

static bool add_edge(Allocator *allocator, uint32_t first, uint32_t second) {
    if (first == second || (first < MIR_PHYSICAL_COUNT && second < MIR_PHYSICAL_COUNT) ||
        mir_class(allocator->function, first) != mir_class(allocator->function, second) ||
        has_edge(allocator, first, second, true))
        return false;
    if (first >= MIR_PHYSICAL_COUNT) {
        VECTOR_PUSH(&allocator->arena, allocator->neighbors[first], second);
        allocator->degree[first]++;
    }
    if (second >= MIR_PHYSICAL_COUNT) {
        VECTOR_PUSH(&allocator->arena, allocator->neighbors[second], first);
        allocator->degree[second]++;
    }
    return true;
}

static bool defines_virtual(const uint32_t *definitions, int count) {
    for (int index = 0; index < count; index++)
        if (definitions[index] >= MIR_PHYSICAL_COUNT) return true;
    return false;
}

/* The liveness pass uses weight zero. With final live-out sets the same
 * backward walk also records conflicts, copy preferences and spill costs. */
static void scan_block(Allocator *allocator, const MirBlock *block, RegSet *live, double weight) {
    for (uint32_t index = block->instructions.length; index-- > 0;) {
        const MirInstruction *instruction = &block->instructions.data[index];
        uint32_t uses[MAX_OPERANDS], definitions[MAX_OPERANDS];
        int use_count, definition_count, operand;
        operands(allocator, instruction, uses, &use_count, definitions, &definition_count);
        if (weight) {
            for (operand = 0; operand < use_count; operand++) allocator->cost[uses[operand]] += weight;
            if (is_copy(allocator, instruction) && use_count == 1 && definition_count == 1) {
                Move move = {definitions[0], uses[0]};
                regset_del(live, uses[0]); /* a copy does not interfere with its source */
                VECTOR_PUSH(&allocator->arena, allocator->moves, move);
            }
            /* Simultaneous definitions interfere. A call clobbering only
             * physical registers needs no edges among those registers. */
            if (definition_count > 1 && defines_virtual(definitions, definition_count))
                for (operand = 0; operand < definition_count; operand++)
                    regset_add(&allocator->arena, live, definitions[operand]);
            for (operand = 0; operand < definition_count; operand++) {
                allocator->cost[definitions[operand]] += weight;
                for (uint32_t item = 0; item < live->length; item++)
                    add_edge(allocator, definitions[operand], live->data[item]);
            }
        }
        for (operand = 0; operand < definition_count; operand++) regset_del(live, definitions[operand]);
        for (operand = 0; operand < use_count; operand++) regset_add(&allocator->arena, live, uses[operand]);
    }
}

/* Each backward jump adds one level of nesting between its ends. */
static void build_graph(Allocator *allocator, RegSet *live_out) {
    const MirBlock *blocks = allocator->function->blocks.data;
    uint32_t count = allocator->function->blocks.length, depth = 0;
    uint32_t *change = arena_alloc(&allocator->arena, ((size_t)count + 1) * sizeof *change);
    for (uint32_t block = 0; block < count; block++) {
        for (uint32_t edge = 0; edge < blocks[block].successors.length; edge++) {
            uint32_t first = blocks[block].successors.data[edge];
            if (first > block) continue;
            change[first]++;
            change[block + 1]--;
        }
    }
    for (uint32_t block = 0; block < count; block++) {
        double weight = 1;
        depth += change[block];
        for (uint32_t level = 0; level < depth && level < 4; level++) weight *= 10;
        scan_block(allocator, &blocks[block], &live_out[block], weight);
    }
}

/* ---------------- copy coalescing ---------------- */

static uint32_t representative(const Allocator *allocator, uint32_t reg) {
    uint32_t *alias = allocator->alias;
    while (alias[reg] != reg) {
        alias[reg] = alias[alias[reg]];
        reg = alias[reg];
    }
    return reg;
}

static bool constrains(const Allocator *allocator, uint32_t reg, uint32_t colors) {
    return allocator->alias[reg] == reg &&
           (reg < MIR_PHYSICAL_COUNT || allocator->degree[reg] >= colors);
}

/* A loop variable can have thousands of low-degree neighbors. Keep a
 * shorter list only if a merge test actually scans past the first 64. */
static void cache_constraints(Allocator *allocator, uint32_t reg, uint32_t colors) {
    Arena *arena = &allocator->arena;
    const RegisterList *all = &allocator->neighbors[reg];
    if (!allocator->constraints)
        allocator->constraints = arena_alloc(arena, allocator->register_count * sizeof *all);
    RegisterList *list = &allocator->constraints[reg];
    list->capacity = MIR_CLASS_SIZE;
    list->data = arena_alloc(arena, list->capacity * sizeof *list->data);
    for (uint32_t index = 0; index < all->length; index++) {
        uint32_t other = all->data[index];
        if (constrains(allocator, other, colors)) VECTOR_PUSH(arena, *list, other);
    }
}

static bool can_merge(Allocator *allocator, uint32_t kept, uint32_t merged, uint32_t stamp) {
    uint32_t colors = allocator->colors[mir_class(allocator->function, kept)];
    bool fixed = kept < MIR_PHYSICAL_COUNT;
    if (!fixed && (uint64_t)allocator->degree[kept] + allocator->degree[merged] < colors) return true;
    uint32_t high = 0;
    for (unsigned pass = fixed ? 1 : 0; pass < 2; pass++) {
        uint32_t reg = pass ? merged : kept;
        const RegisterList *list = &allocator->neighbors[reg];
        if (allocator->constraints && allocator->constraints[reg].data)
            list = &allocator->constraints[reg];
        for (uint32_t index = 0; index < list->length; index++) {
            if (index == 2 * MIR_CLASS_SIZE && list == &allocator->neighbors[reg])
                cache_constraints(allocator, reg, colors);
            uint32_t neighbor = list->data[index];
            if (!constrains(allocator, neighbor, colors)) continue;
            if (fixed) { /* George: every high-degree virtual must already interfere. */
                if (neighbor >= MIR_PHYSICAL_COUNT && !has_edge(allocator, neighbor, kept, false))
                    return false;
            } else if (allocator->seen[neighbor] != stamp) { /* Briggs: count the union once. */
                if (++high == colors) return false;
                allocator->seen[neighbor] = stamp;
            }
        }
    }
    return true;
}

static void record_constraint(Allocator *allocator, uint32_t reg, uint32_t other) {
    RegisterList *list = &allocator->constraints[reg];
    if (list->data) VECTOR_PUSH(&allocator->arena, *list, other);
}

static void merge(Allocator *allocator, uint32_t kept, uint32_t merged) {
    const RegisterList *list = &allocator->neighbors[merged];
    uint32_t colors = allocator->colors[mir_class(allocator->function, kept)];
    bool high = constrains(allocator, kept, colors);
    allocator->alias[merged] = kept;
    allocator->cost[kept] += allocator->cost[merged];
    for (uint32_t index = 0; index < list->length; index++) {
        uint32_t neighbor = list->data[index];
        /* A retired neighbor already has a separate entry for its representative. */
        if (allocator->alias[neighbor] != neighbor) continue;
        if (neighbor >= MIR_PHYSICAL_COUNT) allocator->degree[neighbor]--;
        if (!add_edge(allocator, neighbor, kept) || !allocator->constraints) continue;
        if (high) record_constraint(allocator, neighbor, kept);
        if (constrains(allocator, neighbor, colors)) record_constraint(allocator, kept, neighbor);
    }
    /* Only the surviving register can gain neighbors in a merge. */
    if (allocator->constraints && !high && allocator->degree[kept] >= colors) {
        const RegisterList *neighbors = &allocator->neighbors[kept];
        for (uint32_t index = 0; index < neighbors->length; index++)
            record_constraint(allocator, neighbors->data[index], kept);
    }
}

static void coalesce(Allocator *allocator) {
    bool changed = true;
    uint32_t index;
    while (changed) {
        changed = false;
        for (index = 0; index < allocator->moves.length; index++) {
            uint32_t kept = representative(allocator, allocator->moves.data[index].destination),
                     merged = representative(allocator, allocator->moves.data[index].source);
            if (kept == merged) continue;
            if (merged < MIR_PHYSICAL_COUNT) {
                uint32_t swapped = kept;
                kept = merged;
                merged = swapped;
            }
            if (merged < MIR_PHYSICAL_COUNT ||
                mir_class(allocator->function, kept) != mir_class(allocator->function, merged) ||
                has_edge(allocator, kept, merged, false) || !can_merge(allocator, kept, merged, index + 1))
                continue;
            merge(allocator, kept, merged);
            changed = true;
        }
        /* Move indices repeat on the next pass. Coloring also needs fresh marks. */
        memset(allocator->seen, 0, allocator->register_count * sizeof *allocator->seen);
    }
}

/* ---------------- coloring ---------------- */

static double spill_price(const Allocator *allocator, uint32_t reg) {
    return allocator->cost[reg] / (allocator->degree[reg] + 1);
}

/* Degrees only fall, so a cached price is a lower bound. Refresh just the
 * minimum until it stays at the root. Ties still go to the lowest register. */
static uint32_t spill_candidate(Allocator *allocator, MinHeap *heap, uint32_t left, const uint8_t *gone) {
    if (!heap->data) {
        heap->capacity = left;
        heap->data = arena_alloc(&allocator->arena, (size_t)left * sizeof *heap->data);
        for (uint32_t reg = MIR_PHYSICAL_COUNT; reg < allocator->register_count; reg++)
            if (!gone[reg]) heap->data[heap->length++] = (HeapItem){spill_price(allocator, reg), reg};
        for (uint32_t index = heap->length / 2; index-- > 0;) heap_sift_down(heap, index);
    }
    for (;;) {
        uint32_t reg = heap->data[0].index;
        if (gone[reg]) {
            heap_pop(heap);
            continue;
        }
        heap->data[0].priority = spill_price(allocator, reg);
        heap_sift_down(heap, 0);
        if (heap->data[0].index == reg) return reg;
    }
}

/* Remove low-degree registers first. Most functions never need the heap. */
static RegisterList simplify(Allocator *allocator) {
    RegisterList stack = {0}, trivial = {0};
    uint8_t *gone = arena_alloc(&allocator->arena, allocator->register_count);
    MinHeap heap = {0};
    uint32_t left = 0;

    for (uint32_t reg = MIR_PHYSICAL_COUNT; reg < allocator->register_count; reg++) {
        if (allocator->alias[reg] != reg || allocator->cost[reg] == 0) {
            gone[reg] = 1;
            continue;
        }
        left++;
        if (allocator->degree[reg] < allocator->colors[mir_class(allocator->function, reg)])
            VECTOR_PUSH(&allocator->arena, trivial, reg);
    }
    while (left) {
        uint32_t pick = trivial.length ? trivial.data[--trivial.length] :
                                         spill_candidate(allocator, &heap, left, gone);
        gone[pick] = 1;
        left--;
        VECTOR_PUSH(&allocator->arena, stack, pick);
        /* Coloring runs backwards. Only neighbors still in the graph can
         * already have a color when we get back to this register. */
        RegisterList *list = &allocator->neighbors[pick];
        uint32_t active = 0;
        for (uint32_t index = 0; index < list->length; index++) {
            uint32_t neighbor = representative(allocator, list->data[index]);
            if (gone[neighbor] || allocator->seen[neighbor] == pick) continue;
            allocator->seen[neighbor] = pick;
            list->data[active++] = neighbor;
            if (neighbor >= MIR_PHYSICAL_COUNT &&
                allocator->degree[neighbor]-- == allocator->colors[mir_class(allocator->function, neighbor)])
                VECTOR_PUSH(&allocator->arena, trivial, neighbor);
        }
        list->length = active;
    }
    return stack;
}

/* Colors the registers; those without a color keep MIR_NO_REG. */
static uint32_t select_colors(Allocator *allocator, RegisterList stack) {
    /* Only copies between distinct representatives can influence the color. */
    RegisterList *partners = NULL;
    uint32_t spilled = 0, index, order_index;
    for (index = 0; index < allocator->moves.length; index++) {
        const Move *move = &allocator->moves.data[index];
        uint32_t dest = representative(allocator, move->destination);
        uint32_t source = representative(allocator, move->source);
        if (dest == source || mir_class(allocator->function, dest) != mir_class(allocator->function, source))
            continue;
        if (!partners)
            partners = arena_alloc(&allocator->arena, allocator->register_count * sizeof *partners);
        if (dest >= MIR_PHYSICAL_COUNT) VECTOR_PUSH(&allocator->arena, partners[dest], source);
        if (source >= MIR_PHYSICAL_COUNT) VECTOR_PUSH(&allocator->arena, partners[source], dest);
    }
    while (stack.length) {
        uint32_t reg = stack.data[--stack.length];
        int reg_class = mir_class(allocator->function, reg);
        uint32_t available = allocator->target->allocatable[reg_class],
                 base = reg_class == MIR_FLOAT ? MIR_FIRST_FLOAT : 0;
        for (index = 0; index < allocator->neighbors[reg].length; index++) {
            uint32_t color = allocator->color[allocator->neighbors[reg].data[index]];
            if (color != MIR_NO_REG) available &= ~(1u << (color - base));
        }
        for (index = 0; available && partners && index < partners[reg].length; index++) {
            uint32_t color = allocator->color[partners[reg].data[index]];
            if (color != MIR_NO_REG && (available >> (color - base) & 1)) {
                available = 1u << (color - base);
                break;
            }
        }
        for (order_index = 0; available && order_index < MIR_CLASS_SIZE; order_index++) {
            uint32_t color = allocator->target->order[reg_class][order_index];
            if (available >> color & 1) {
                allocator->color[reg] = base + color;
                break;
            }
        }
        if (allocator->color[reg] == MIR_NO_REG) spilled++;
    }
    return spilled;
}

/* ---------------- spilling to the stack frame ---------------- */

static int64_t slot_of(const Allocator *allocator, uint32_t reg) {
    if (reg < MIR_PHYSICAL_COUNT || reg >= allocator->register_count) return 0;
    return allocator->slot[representative(allocator, reg)];
}

static MirInstruction spill_move(Allocator *allocator, uint32_t reg, int64_t slot, bool load) {
    const MirTarget *target = allocator->target;
    int reg_class = mir_class(allocator->function, reg);
    MirInstruction instruction = {0};
    instruction.opcode = load ? target->spill_load[reg_class] : target->spill_store[reg_class];
    instruction.width = target->spill_width;
    instruction.operands[load ? 0 : 1] = mir_reg(reg);
    instruction.operands[load ? 1 : 0] = mir_memory(MIR_FRAME, slot);
    return instruction;
}

typedef struct {
    int64_t slot;
    uint32_t temp;
    bool read, write;
} Spill;

/* All occurrences of a spilled value in one instruction share a temporary.
 * A read and a write of the same slot need one load and one store. */
static void replace_spill(Allocator *allocator, Spill *spills, int *count, uint32_t *reg, char role) {
    int64_t slot = slot_of(allocator, *reg);
    if (!slot) return;
    int index = 0;
    while (index < *count && spills[index].slot != slot) index++;
    Spill *spill = &spills[index];
    if (index == *count) {
        MirFunction *function = allocator->function;
        uint32_t temp = mir_new_reg(function, mir_class(function, *reg));
        *spill = (Spill){.slot = slot, .temp = temp};
        (*count)++;
    }
    spill->read |= role != 'd';
    spill->write |= role != 'u';
    *reg = spill->temp;
}

static void rewrite_block(Allocator *allocator, MirBlock *block) {
    Arena *arena = &allocator->function->arena;
    uint32_t length = block->instructions.length;
    if (!length) return;

    /* Keep the old stream only for this round. Reuse the block's capacity. */
    size_t bytes = length * sizeof *block->instructions.data;
    MirInstruction *original = arena_alloc(&allocator->arena, bytes);
    memcpy(original, block->instructions.data, bytes);
    block->instructions.length = 0;
    for (uint32_t index = 0; index < length; index++) {
        MirInstruction instruction = original[index];
        const MirOpcodeInfo *info = &allocator->target->opcode_table[instruction.opcode];
        Spill spills[EXPLICIT_REGISTERS];
        int count = 0;

        /* A copy from or to memory is a single instruction. */
        if (is_copy(allocator, &instruction)) {
            uint32_t dest = instruction.operands[0].reg, source = instruction.operands[1].reg;
            int64_t dest_slot = slot_of(allocator, dest), source_slot = slot_of(allocator, source);
            if (dest_slot && source_slot) {
                if (dest_slot == source_slot) continue;
            } else if (dest_slot || source_slot) {
                MirInstruction move = dest_slot ? spill_move(allocator, source, dest_slot, false)
                                                : spill_move(allocator, dest, source_slot, true);
                VECTOR_PUSH(arena, block->instructions, move);
                continue;
            }
        }
        for (int item = 0; item < 2; item++) {
            MirOperand *operand = &instruction.operands[item];
            char role = operand_role(info, operand, item);
            if (!role) continue;
            replace_spill(allocator, spills, &count, &operand->reg, role);
            if (operand->index != MIR_NO_REG)
                replace_spill(allocator, spills, &count, &operand->index, 'u');
        }
        for (int item = 0; item < count; item++)
            if (spills[item].read)
                VECTOR_PUSH(arena, block->instructions,
                            spill_move(allocator, spills[item].temp, spills[item].slot, true));
        VECTOR_PUSH(arena, block->instructions, instruction);
        for (int item = 0; item < count; item++)
            if (spills[item].write)
                VECTOR_PUSH(arena, block->instructions,
                            spill_move(allocator, spills[item].temp, spills[item].slot, false));
    }
}

static void rewrite(Allocator *allocator) {
    uint32_t reg, block_index;
    uint32_t width = allocator->target->spill_width;
    allocator->slot =
        arena_alloc(&allocator->arena, (size_t)allocator->register_count * sizeof *allocator->slot);
    for (reg = MIR_PHYSICAL_COUNT; reg < allocator->register_count; reg++)
        if (allocator->alias[reg] == reg && allocator->cost[reg] != 0 &&
            allocator->color[reg] == MIR_NO_REG)
            allocator->slot[reg] = mir_slot(allocator->function, width, width);
    for (block_index = 0; block_index < allocator->function->blocks.length; block_index++)
        rewrite_block(allocator, &allocator->function->blocks.data[block_index]);
}

/* ---------------- all together ---------------- */

static void assign(const Allocator *allocator, uint32_t *reg) {
    if (mir_is_reg(*reg) && *reg >= MIR_PHYSICAL_COUNT)
        *reg = allocator->color[representative(allocator, *reg)];
}

/* Record clobbers in the final assignment pass so frame planning needs no
 * second walk of the instruction stream. */
static void assign_registers(Allocator *allocator) {
    MirFunction *function = allocator->function;
    uint64_t written = 0;
    for (uint32_t block = function->blocks.length; block-- > 0;) {
        MirBlock *body = &function->blocks.data[block];
        uint32_t kept = 0;
        for (uint32_t index = 0; index < body->instructions.length; index++) {
            MirInstruction *instruction = &body->instructions.data[index];
            const MirOpcodeInfo *info = &allocator->target->opcode_table[instruction->opcode];
            written |= instruction->implicit_definitions;
            for (int item = 0; item < 2; item++) {
                MirOperand *operand = &instruction->operands[item];
                char role = operand_role(info, operand, item);
                if (!role) continue;
                assign(allocator, &operand->reg);
                if (operand->index != MIR_NO_REG) assign(allocator, &operand->index);
                if (role != 'u' && role != '-') written |= MIR_BIT(operand->reg);
            }
            if (info->is_copy && instruction->operands[0].reg == instruction->operands[1].reg)
                continue;
            if (kept != index) body->instructions.data[kept] = *instruction;
            kept++;
        }
        body->instructions.length = kept;
        /* Coalescing phi copies can leave a bare jump. Walking backwards
         * bypasses a whole chain of forward jumps in one pass. */
        MirInstruction *last = kept ? &body->instructions.data[kept - 1] : NULL;
        if (last && last->opcode == function->jump) {
            const MirBlock *to = &function->blocks.data[last->operands[0].immediate];
            if (to->instructions.length == 1 && to->instructions.data[0].opcode == function->jump)
                last->operands[0] = to->instructions.data[0].operands[0];
        }
    }
    function->written = written;
}

bool mir_allocate_registers(Compiler *compiler, const IrSymbol *symbol,
                            MirFunction *function, const MirTarget *target) {
    uint32_t first_temp = MIR_PHYSICAL_COUNT + function->classes.length;

    if (compiler->failed) return false;
    /* A spill round can push an initially valid frame past the limit. */
    while (function->frame_size <= FRAME_LIMIT) {
        uint32_t count = MIR_PHYSICAL_COUNT + function->classes.length, reg;
        Allocator allocator = {.function = function, .target = target, .register_count = count};
        Arena *arena = &allocator.arena;
        for (int kind = MIR_INT; kind <= MIR_FLOAT; kind++)
            for (uint32_t mask = target->allocatable[kind]; mask; mask &= mask - 1)
                allocator.colors[kind]++;
        allocator.neighbors = arena_alloc(arena, count * sizeof *allocator.neighbors);
        allocator.degree = arena_alloc(arena, count * sizeof *allocator.degree);
        allocator.seen = arena_alloc(arena, count * sizeof *allocator.seen);
        allocator.alias = arena_alloc(arena, count * sizeof *allocator.alias);
        allocator.color = arena_alloc(arena, count * sizeof *allocator.color);
        allocator.cost = arena_alloc(arena, count * sizeof *allocator.cost);
        for (reg = 0; reg < count; reg++) {
            allocator.alias[reg] = reg;
            allocator.color[reg] = reg < MIR_PHYSICAL_COUNT ? reg : MIR_NO_REG;
        }

        build_graph(&allocator, liveness(&allocator));
        /* Only spill rewriting appends registers after the first round. */
        for (reg = first_temp; reg < count; reg++) allocator.cost[reg] = 1e30;
        coalesce(&allocator);
        uint32_t spilled = select_colors(&allocator, simplify(&allocator));
        if (spilled)
            rewrite(&allocator);
        else
            assign_registers(&allocator);
        arena_free(arena);
        if (!spilled) return true;
    }
    compile_error(compiler, symbol->line, "the stack frame of $%s is too large", symbol->name);
    return false;
}
