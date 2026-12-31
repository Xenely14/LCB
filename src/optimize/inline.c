/* Decide which calls to inline in callee-first order, then expand original
 * bodies into the functions that will be emitted. A chain of single-use
 * functions thus copies each body once instead of copying a growing suffix
 * at every link. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "optimize.h"

enum { INLINE_SIZE_LIMIT = 24, INLINE_ONCE_LIMIT = 256, INLINE_LOOP_BUDGET = 1024 };

typedef struct {
    uint32_t calls;       /* direct calls in the original module */
    uint32_t caller, call_block; /* only used for a single call site */
    uint32_t *loop_ends, loop_cost;
    uint32_t size;        /* expanded instruction count, capped above the limit */
    uint32_t parameters;  /* copies at entry, including the closure environment */
    uint32_t returns;     /* returns with a value, before expanding any calls */
    uint32_t visit, low; /* DFS number and low link. Clear low when the component closes. */
    bool recursive;
    bool eligible;
    bool expand;         /* may still need a separate body after inlining */
    bool has_inline;     /* contains at least one call selected for inlining */
} InlineInfo;

typedef struct {
    IrModule *module;
    InlineInfo *info;
    uint32_t *order;      /* function symbols, callees before callers */
    uint32_t order_length;
    uint32_t *pending;    /* functions not yet assigned to a component */
    bool interposable_exports;
    Arena *arena;
} CallGraph;

/* A direct call has a known body only when the linker binds it locally. */
static const IrSymbol *direct_callee(const CallGraph *graph, const IrInstruction *call) {
    const IrSymbol *symbol = ir_symbol_operand(graph->module, call->first);
    if (!symbol || symbol->kind != IR_SYMBOL_FUNCTION || (symbol->flags & IR_SYMBOL_EXTERN))
        return NULL;
    if (graph->interposable_exports && ir_symbol_exported(symbol)) return NULL;
    return symbol;
}

/* Iterative Tarjan traversal. Mark recursive components, including self-calls.
 * A caller outside the component may still be inlined into its own callers. */
typedef struct {
    uint32_t symbol;
    uint32_t next_block, next_instruction;
} Frame;

static const IrSymbol *next_callee(const CallGraph *graph, Frame *frame) {
    const IrFunction *function = graph->module->symbols.data[frame->symbol].function;
    while (frame->next_block < function->blocks.length) {
        const IrBlock *block = &function->blocks.data[frame->next_block];
        while (frame->next_instruction < block->instructions.length) {
            const IrInstruction *instruction = &block->instructions.data[frame->next_instruction++];
            if (instruction->opcode != IR_OP_CALL) continue;
            const IrSymbol *callee = direct_callee(graph, instruction);
            if (callee) return callee;
        }
        frame->next_block++;
        frame->next_instruction = 0;
    }
    return NULL;
}

static void build_order(CallGraph *graph, Frame *stack, uint32_t start) {
    uint32_t depth = 1, pending = 0;
    stack[0] = (Frame){.symbol = start};
    while (depth) {
        Frame *frame = &stack[depth - 1];
        InlineInfo *info = &graph->info[frame->symbol];
        if (!info->visit) {
            graph->pending[pending++] = frame->symbol;
            info->low = info->visit = graph->order_length + pending;
        }
        const IrSymbol *callee = next_callee(graph, frame);
        if (callee) {
            uint32_t index = (uint32_t)(callee - graph->module->symbols.data);
            InlineInfo *target = &graph->info[index];
            target->calls++;
            target->caller = frame->symbol;
            target->call_block = frame->next_block;
            if (!target->visit) stack[depth++] = (Frame){.symbol = index};
            else if (target == info) info->recursive = true;
            else if (target->low && target->visit < info->low) info->low = target->visit;
            continue;
        }

        depth--;
        if (info->low < info->visit) {
            InlineInfo *parent = &graph->info[stack[depth - 1].symbol];
            if (info->low < parent->low) parent->low = info->low;
            continue;
        }
        bool cycle = graph->pending[pending - 1] != frame->symbol;
        uint32_t member;
        do {
            member = graph->pending[--pending];
            graph->info[member].low = 0;
            graph->info[member].recursive |= cycle;
            graph->order[graph->order_length++] = member;
        } while (member != frame->symbol);
    }
}

/* Count the body as it would look after inlining. A call adds the expanded
 * body, argument copies, an entry jump and (if used) a copy at each value
 * return. Only the original returns of this function remain returns. */
static void summarize_function(CallGraph *graph, uint32_t symbol_index, IrError *error) {
    const IrSymbol *symbol = &graph->module->symbols.data[symbol_index];
    InlineInfo *info = &graph->info[symbol_index];
    IrFunction *function = symbol->function;
    bool blocked = info->recursive;
    uint32_t block, index, parameter;

    info->parameters = function->environment != IR_NONE;
    for (parameter = 0; parameter < function->parameters.length; parameter++)
        info->parameters += function->parameters.data[parameter].local != IR_NONE;

    for (block = 0; block < function->blocks.length; block++) {
        IrBlock *body = &function->blocks.data[block];
        for (index = 0; index < body->instructions.length; index++) {
            IrInstruction *instruction = &body->instructions.data[index];
            const IrSymbol *callee = instruction->opcode == IR_OP_CALL
                                         ? direct_callee(graph, instruction)
                                         : NULL;
            uint64_t size = (uint64_t)info->size + 1;
            uint32_t operand_index = 0;
            IrOperand *operand;

            info->returns += instruction->opcode == IR_OP_RET && instruction->first;
            /* Outside the entry block, even a fixed count can create a new slot per iteration. */
            blocked |= instruction->opcode == IR_OP_VASTART ||
                       (instruction->opcode == IR_OP_ALLOCA &&
                        (block || (instruction->first && !ir_is_constant(instruction->first))));
            if (callee) {
                const InlineInfo *target = &graph->info[callee - graph->module->symbols.data];
                if (target->eligible) {
                    info->has_inline = true;
                    size += (uint64_t)target->size + target->parameters;
                    if (instruction->result) size += target->returns;
                    operand_index = 1; /* Skip this call target, but keep possible callbacks. */
                } else if (callee->function->flags & IR_FUNCTION_INLINE) {
                    error->line = instruction->line;
                    snprintf(error->message, sizeof error->message,
                             "$%s cannot be inline: it is recursive, or has vastart or a dynamic alloca",
                             callee->name);
                    return;
                }
            }
            for (; (operand = ir_operand(function, instruction, operand_index)); operand_index++) {
                const IrSymbol *reference = ir_symbol_operand(graph->module, *operand);
                if (reference) graph->info[reference - graph->module->symbols.data].expand = true;
            }
            info->size = size > INLINE_LOOP_BUDGET ? INLINE_LOOP_BUDGET + 1 : (uint32_t)size;
        }
    }
    if (blocked || (function->flags & (IR_FUNCTION_NOINLINE | IR_FUNCTION_NAKED))) return;
    info->eligible = (function->flags & IR_FUNCTION_INLINE) || info->size <= INLINE_SIZE_LIMIT;
    if (info->eligible || ir_symbol_exported(symbol) || info->calls != 1) return;
    if (info->size <= INLINE_ONCE_LIMIT) {
        info->eligible = true;
        return;
    }

    /* A loop can pay for a larger single-use body. Charge the caller's
     * existing locals too, to bound the extra register allocation work. */
    InlineInfo *caller = &graph->info[info->caller];
    const IrFunction *body = graph->module->symbols.data[info->caller].function;
    if ((uint64_t)body->locals.length + caller->loop_cost + info->size > INLINE_LOOP_BUDGET) return;
    if (!caller->loop_ends) caller->loop_ends = ir_loop_ends(body, graph->arena);
    if (info->call_block < caller->loop_ends[info->call_block]) {
        caller->loop_cost += info->size;
        info->eligible = true;
    }
}

/* ---------------- copying a callee's body into a call site ---------------- */

/* Local zero is reserved. The other locals form a contiguous range in the caller. */
static IrOperand remap_operand(IrOperand operand, uint32_t shift) {
    return !operand || ir_is_constant(operand) ? operand : operand + shift;
}

static void emit_copy(Arena *arena, const IrFunction *caller, IrBlock *block,
                      IrOperand result, IrOperand value, uint32_t line) {
    IrInstruction copy = { .opcode = IR_OP_COPY, .type = caller->locals.data[result].type,
                           .result = result, .first = value, .line = line };
    VECTOR_PUSH(arena, block->instructions, copy);
}

/* Appends one instruction of the callee, with every local and block index of
 * the caller it now belongs to. `ret` becomes a copy of the result (if any)
 * and a jump to where the call used to continue. */
static void copy_instruction(IrModule *module, IrFunction *caller, IrBlock *target,
                             const IrFunction *callee, const IrInstruction *source,
                             uint32_t local_shift, uint32_t block_shift,
                             const IrInstruction *call, uint32_t continuation) {
    Arena *arena = &module->arena;
    IrInstruction copy = *source;
    uint32_t index;

    copy.result = remap_operand(source->result, local_shift);
    switch (source->opcode) {
    case IR_OP_ALLOCA:
        /* Only constant-size entry allocations pass the eligibility check. */
        copy.flags |= IR_FLAG_INLINE_SLOT;
        break;
    case IR_OP_RET:
        if (call->result && source->first)
            emit_copy(arena, caller, target, call->result, remap_operand(source->first, local_shift), source->line);
        copy = (IrInstruction){ .opcode = IR_OP_JMP, .second = continuation, .line = source->line };
        break;
    case IR_OP_JMP: copy.second = block_shift + source->second; break;
    case IR_OP_BR:
        copy.first = remap_operand(source->first, local_shift);
        copy.second = block_shift + source->second;
        copy.third = block_shift + source->third;
        break;
    case IR_OP_SWITCH:
        copy.first = remap_operand(source->first, local_shift);
        copy.second = block_shift + source->second;
        copy.extra = caller->cases.length;
        for (index = 0; index < source->count; index++) {
            IrCase item = callee->cases.data[source->extra + index];
            item.block += block_shift;
            VECTOR_PUSH(arena, caller->cases, item);
        }
        break;
    case IR_OP_CALL:
        copy.first = remap_operand(source->first, local_shift);
        copy.second = remap_operand(source->second, local_shift);
        copy.extra = caller->arguments.length;
        for (index = 0; index < source->count; index++) {
            IrArgument argument = callee->arguments.data[source->extra + index];
            argument.value = remap_operand(argument.value, local_shift);
            VECTOR_PUSH(arena, caller->arguments, argument);
        }
        break;
    case IR_OP_PHI:
        copy.extra = caller->incoming.length;
        for (index = 0; index < source->count; index++) {
            IrIncoming incoming = callee->incoming.data[source->extra + index];
            incoming.block += block_shift;
            incoming.value = remap_operand(incoming.value, local_shift);
            VECTOR_PUSH(arena, caller->incoming, incoming);
        }
        break;
    case IR_OP_ASM: {
        IrAsm inline_asm = callee->inline_asms.data[source->extra];
        const IrAsmInput *inputs = inline_asm.inputs.data;
        inline_asm.inputs.capacity = inline_asm.inputs.length;
        if (inline_asm.inputs.length)
            inline_asm.inputs.data = arena_alloc(arena, (size_t)inline_asm.inputs.length * sizeof *inputs);
        for (index = 0; index < inline_asm.inputs.length; index++) {
            inline_asm.inputs.data[index] = inputs[index];
            inline_asm.inputs.data[index].value = remap_operand(inputs[index].value, local_shift);
        }
        copy.extra = caller->inline_asms.length;
        VECTOR_PUSH(arena, caller->inline_asms, inline_asm);
        break;
    }
    default:
        copy.first = remap_operand(source->first, local_shift);
        copy.second = remap_operand(source->second, local_shift);
        copy.third = remap_operand(source->third, local_shift);
        break;
    }
    VECTOR_PUSH(arena, target->instructions, copy);
}

/* The caller prefix and copied blocks have known sizes. Avoid growing one vector per split. */
static void reserve_block(Arena *arena, IrBlock *block, uint64_t count) {
    IrInstruction *prior = block->instructions.data;
    if (count > UINT32_MAX || count > SIZE_MAX / sizeof *prior) abort();
    block->instructions.data = arena_alloc(arena, (size_t)count * sizeof *prior);
    block->instructions.capacity = (uint32_t)count;
    if (block->instructions.length)
        memcpy(block->instructions.data, prior, (size_t)block->instructions.length * sizeof *prior);
}

static uint32_t inline_call(IrModule *module, IrFunction *caller,
                            uint32_t block_index, uint32_t instruction_index,
                            const IrFunction *callee, uint32_t parameters) {
    Arena *arena = &module->arena;
    IrBlock *entry = &caller->blocks.data[block_index];
    IrInstruction call = entry->instructions.data[instruction_index];
    uint32_t local_shift = caller->locals.length - 1;
    uint32_t continuation_index = caller->blocks.length;
    uint32_t block_shift = continuation_index + 1;
    for (uint32_t local = 1; local < callee->locals.length; local++)
        VECTOR_PUSH(arena, caller->locals, callee->locals.data[local]);

    IrBlock continuation = { .name = "resume", .line = call.line, .defined = true };
    /* Split at the call without copying the tail. With no arguments the
     * jump fits in the call slot. Otherwise copy only the prefix. */
    continuation.instructions.data = entry->instructions.data + instruction_index + 1;
    continuation.instructions.length = entry->instructions.length - (instruction_index + 1);
    continuation.instructions.capacity = entry->instructions.capacity - (instruction_index + 1);
    entry->instructions.length = instruction_index;
    entry->instructions.capacity = instruction_index + 1;
    if (parameters) reserve_block(arena, entry, (uint64_t)instruction_index + parameters + 1);

    if (callee->environment)
        emit_copy(arena, caller, entry, callee->environment + local_shift, call.second, call.line);
    for (uint32_t index = 0; index < callee->parameters.length; index++) {
        IrOperand parameter = callee->parameters.data[index].local;
        if (parameter)
            emit_copy(arena, caller, entry, parameter + local_shift,
                      caller->arguments.data[call.extra + index].value, call.line);
    }
    IrInstruction enter = { .opcode = IR_OP_JMP, .second = block_shift, .line = call.line };
    VECTOR_PUSH(arena, entry->instructions, enter);
    VECTOR_PUSH(arena, caller->blocks, continuation);

    for (uint32_t block = 0; block < callee->blocks.length; block++) {
        const IrBlock *source = &callee->blocks.data[block];
        IrBlock copy = { .name = source->name, .line = source->line, .defined = true };
        uint32_t count = source->instructions.length;
        bool value_return = call.result && count && source->instructions.data[count - 1].opcode == IR_OP_RET;
        reserve_block(arena, &copy, (uint64_t)count + value_return);
        for (uint32_t index = 0; index < count; index++)
            copy_instruction(module, caller, &copy, callee, &source->instructions.data[index],
                             local_shift, block_shift, &call, continuation_index);
        VECTOR_PUSH(arena, caller->blocks, copy);
    }
    return continuation_index;
}

typedef struct {
    uint32_t block, continuation;
} BlockSplit;

/* If a block was split, its original terminator is now in its last
 * continuation. Resolve these links in reverse order so even a long run
 * of calls needs just one lookup per phi input. Branch targets still
 * enter at the original block. */
static void remap_predecessors(IrFunction *function, Arena *scratch,
                               const BlockSplit *splits, uint32_t count) {
    uint32_t index;
    uint32_t *exit = arena_alloc(scratch, (size_t)function->blocks.length * sizeof *exit);
    while (count) {
        BlockSplit split = splits[--count];
        uint32_t last = exit[split.continuation];
        exit[split.block] = last ? last : split.continuation;
    }
    for (index = 0; index < function->incoming.length; index++) {
        IrIncoming *incoming = &function->incoming.data[index];
        if (exit[incoming->block]) incoming->block = exit[incoming->block];
    }
}

static void inline_calls(const CallGraph *graph, IrFunction *function) {
    IrModule *module = graph->module;
    Arena scratch = {0};
    VECTOR(BlockSplit) splits = {0};
    uint32_t block;

    /* Both the continuation and the copied original callee are appended
     * as new blocks. Scanning forward visits them once, without recursion. */
    for (block = 0; block < function->blocks.length; block++) {
        IrBlock *body = &function->blocks.data[block];
        uint32_t index;
        for (index = 0; index < body->instructions.length; index++) {
            const IrInstruction *instruction = &body->instructions.data[index];
            if (instruction->opcode != IR_OP_CALL) continue;
            const IrSymbol *callee = direct_callee(graph, instruction);
            if (!callee) continue;
            const InlineInfo *info = &graph->info[callee - module->symbols.data];
            if (!info->eligible) continue;
            uint32_t tail = inline_call(module, function, block, index, callee->function, info->parameters);
            /* Future copies can refer only to blocks in their own callee. */
            if (function->incoming.length) {
                BlockSplit split = {block, tail};
                VECTOR_PUSH(&scratch, splits, split);
            }
            break;
        }
    }
    if (splits.length)
        remap_predecessors(function, &scratch, splits.data, splits.length);
    arena_free(&scratch);
}

void ir_inline(IrModule *module, const bool *roots, bool interposable_exports, IrError *error) {
    Arena scratch = {0};
    CallGraph graph = {.module = module, .interposable_exports = interposable_exports, .arena = &scratch};
    uint32_t count = module->symbols.length, index;
    Frame *stack = arena_alloc(&scratch, (size_t)count * sizeof *stack);

    graph.info = arena_alloc(&scratch, (size_t)count * sizeof *graph.info);
    graph.order = arena_alloc(&scratch, (size_t)count * sizeof *graph.order);
    graph.pending = arena_alloc(&scratch, (size_t)count * sizeof *graph.pending);
    for (index = 0; index < count; index++) {
        const IrSymbol *symbol = &module->symbols.data[index];
        graph.info[index].expand = roots[index];
        if (symbol->kind == IR_SYMBOL_FUNCTION && !(symbol->flags & IR_SYMBOL_EXTERN) &&
            !graph.info[index].visit)
            build_order(&graph, stack, index);
    }
    for (index = 0; index < graph.order_length && !error->message[0]; index++)
        summarize_function(&graph, graph.order[index], error);

    if (!error->message[0]) {
        /* An eligible callee follows each of its callers in this walk,
         * so its original body is still available for copying. */
        for (index = graph.order_length; index > 0; index--) {
            uint32_t symbol = graph.order[index - 1];
            if (graph.info[symbol].expand && graph.info[symbol].has_inline)
                inline_calls(&graph, module->symbols.data[symbol].function);
        }
    }
    arena_free(&scratch);
}
