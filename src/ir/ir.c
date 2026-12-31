/* Module, types and the instruction table. */
#include <stdio.h>
#include <string.h>

#include "ir.h"

/* syntax: T type, a b c operands, ',' comma, > "to T2", V [volatile],
 * A [align N], N [, count], F field number, O memory order, L M labels (into b and c),
 * ? optional operand, C call, S asm, W case list, P phi list. */
#define INT2 "Ta,b", 'i', "TT", 'T'
#define OVF "Ta,b", 'i', "TT", '1'
#define ICMP "Ta,b", 'n', "TT", '1'
#define FCMP "Ta,b", 'f', "TT", '1'
#define CAST "Ta>", 0, "T", 't'
#define RMW "Ta,b,O", 0, "pT", 'T'

const IrOpcodeInfo ir_opcodes[IR_OP_COUNT] = {
    [IR_OP_ADD] = {"add", INT2},
    [IR_OP_SUB] = {"sub", INT2},
    [IR_OP_MUL] = {"mul", INT2},
    [IR_OP_SDIV] = {"sdiv", INT2},
    [IR_OP_UDIV] = {"udiv", INT2},
    [IR_OP_SREM] = {"srem", INT2},
    [IR_OP_UREM] = {"urem", INT2},
    [IR_OP_SMULH] = {"smulh", INT2},
    [IR_OP_UMULH] = {"umulh", INT2},
    [IR_OP_SADDOF] = {"saddof", OVF},
    [IR_OP_UADDOF] = {"uaddof", OVF},
    [IR_OP_SSUBOF] = {"ssubof", OVF},
    [IR_OP_USUBOF] = {"usubof", OVF},
    [IR_OP_SMULOF] = {"smulof", OVF},
    [IR_OP_UMULOF] = {"umulof", OVF},
    [IR_OP_AND] = {"and", INT2},
    [IR_OP_OR] = {"or", INT2},
    [IR_OP_XOR] = {"xor", INT2},
    [IR_OP_SHL] = {"shl", INT2},
    [IR_OP_LSHR] = {"lshr", INT2},
    [IR_OP_ASHR] = {"ashr", INT2},
    [IR_OP_FADD] = {"fadd", "Ta,b", 'f', "TT", 'T'},
    [IR_OP_FSUB] = {"fsub", "Ta,b", 'f', "TT", 'T'},
    [IR_OP_FMUL] = {"fmul", "Ta,b", 'f', "TT", 'T'},
    [IR_OP_FDIV] = {"fdiv", "Ta,b", 'f', "TT", 'T'},
    [IR_OP_FNEG] = {"fneg", "Ta", 'f', "T", 'T'},
    [IR_OP_CTZ] = {"ctz", "Ta", 'i', "T", 'T'},
    [IR_OP_CLZ] = {"clz", "Ta", 'i', "T", 'T'},
    [IR_OP_POPCOUNT] = {"popcount", "Ta", 'i', "T", 'T'},
    [IR_OP_BSWAP] = {"bswap", "Ta", 'i', "T", 'T'},
    [IR_OP_EQ] = {"eq", ICMP},
    [IR_OP_NE] = {"ne", ICMP},
    [IR_OP_SLT] = {"slt", ICMP},
    [IR_OP_SLE] = {"sle", ICMP},
    [IR_OP_SGT] = {"sgt", ICMP},
    [IR_OP_SGE] = {"sge", ICMP},
    [IR_OP_ULT] = {"ult", ICMP},
    [IR_OP_ULE] = {"ule", ICMP},
    [IR_OP_UGT] = {"ugt", ICMP},
    [IR_OP_UGE] = {"uge", ICMP},
    [IR_OP_FEQ] = {"feq", FCMP},
    [IR_OP_FNE] = {"fne", FCMP},
    [IR_OP_FLT] = {"flt", FCMP},
    [IR_OP_FLE] = {"fle", FCMP},
    [IR_OP_FGT] = {"fgt", FCMP},
    [IR_OP_FGE] = {"fge", FCMP},
    [IR_OP_FORD] = {"ford", FCMP},
    [IR_OP_FUNO] = {"funo", FCMP},
    [IR_OP_COPY] = {"copy", "Ta", 'x', "T", 'T'},
    [IR_OP_SELECT] = {"select", "Ta,b,c", 'x', "1TT", 'T'},
    [IR_OP_ZEXT] = {"zext", CAST},
    [IR_OP_SEXT] = {"sext", CAST},
    [IR_OP_TRUNC] = {"trunc", CAST},
    [IR_OP_FPEXT] = {"fpext", CAST},
    [IR_OP_FPTRUNC] = {"fptrunc", CAST},
    [IR_OP_FPTOSI] = {"fptosi", CAST},
    [IR_OP_FPTOUI] = {"fptoui", CAST},
    [IR_OP_SITOFP] = {"sitofp", CAST},
    [IR_OP_UITOFP] = {"uitofp", CAST},
    [IR_OP_PTRTOINT] = {"ptrtoint", CAST},
    [IR_OP_INTTOPTR] = {"inttoptr", CAST},
    [IR_OP_BITCAST] = {"bitcast", CAST},
    [IR_OP_ALLOCA] = {"alloca", "TNA", 0, "s", 'p'},
    [IR_OP_LOAD] = {"load", "VTaA", 'x', "p", 'T'},
    [IR_OP_STORE] = {"store", "VTa,bA", 'x', "Tp", '-'},
    [IR_OP_MEMCPY] = {"memcpy", "a,b,c", 0, "pps", '-'},
    [IR_OP_MEMMOVE] = {"memmove", "a,b,c", 0, "pps", '-'},
    [IR_OP_MEMSET] = {"memset", "a,b,c", 0, "p8s", '-'},
    [IR_OP_FIELDPTR] = {"fieldptr", "Ta,F", 0, "p", 'p'},
    [IR_OP_ELEMPTR] = {"elemptr", "Ta,b", 0, "ps", 'p'},
    [IR_OP_PTRADD] = {"ptradd", "a,b", 0, "ps", 'p'},
    [IR_OP_TLSADDR] = {"tlsaddr", "a", 0, "", 'p'},
    [IR_OP_ATOMIC_LOAD] = {"atomic load", "Ta,O", 0, "p", 'T'},
    [IR_OP_ATOMIC_STORE] = {"atomic store", "Ta,b,O", 0, "Tp", '-'},
    [IR_OP_ATOMIC_ADD] = {"atomic add", RMW},
    [IR_OP_ATOMIC_SUB] = {"atomic sub", RMW},
    [IR_OP_ATOMIC_AND] = {"atomic and", RMW},
    [IR_OP_ATOMIC_OR] = {"atomic or", RMW},
    [IR_OP_ATOMIC_XOR] = {"atomic xor", RMW},
    [IR_OP_ATOMIC_XCHG] = {"atomic xchg", RMW},
    [IR_OP_CMPXCHG] = {"cmpxchg", "Ta,b,c,O", 0, "pTT", 'T'},
    [IR_OP_FENCE] = {"fence", "O", 0, "", '-'},
    [IR_OP_CALL] = {"call", "C", 0, "", 'T'},
    [IR_OP_VASTART] = {"vastart", "a", 0, "p", '-'},
    [IR_OP_VAARG] = {"vaarg", "Ta", 0, "p", 'T'}, /* a struct/union is allowed too (check_instruction) */
    [IR_OP_ASM] = {"asm", "S", 0, "", 'T'},
    [IR_OP_PHI] = {"phi", "TP", 'x', "", 'T'},
    [IR_OP_JMP] = {"jmp", "L", 0, "", '-'},
    [IR_OP_BR] = {"br", "a,L,M", 0, "1", '-'},
    [IR_OP_SWITCH] = {"switch", "Ta,LW", 'i', "T", '-'},
    [IR_OP_RET] = {"ret", "?", 0, "", '-'},
    [IR_OP_TRAP] = {"trap", "", 0, "", '-'},
    [IR_OP_UNREACHABLE] = {"unreachable", "", 0, "", '-'},
};

const char *const ir_order_names[IR_ORDER_COUNT] = {"relaxed", "acquire", "release", "acqrel",
                                                    "seqcst"};

const char *const ir_convention_names[IR_CONVENTION_COUNT] = {
    "c", "fast", "sysv64", "win64", "cdecl", "stdcall", "fastcall", "thiscall"};

IrOperand *ir_operand(IrFunction *function, IrInstruction *instruction, uint32_t index) {
    switch (instruction->opcode) {
    case IR_OP_JMP: return NULL;
    case IR_OP_BR:
    case IR_OP_SWITCH: return index ? NULL : &instruction->first;
    case IR_OP_CALL: /* the callee, the environment, then the arguments */
        if (index == 0) return &instruction->first;
        if (index == 1) return &instruction->second;
        index -= 2;
        return index < instruction->count
                   ? &function->arguments.data[instruction->extra + index].value
                   : NULL;
    case IR_OP_PHI:
        return index < instruction->count
                   ? &function->incoming.data[instruction->extra + index].value
                   : NULL;
    case IR_OP_ASM: {
        const IrAsm *inline_asm = &function->inline_asms.data[instruction->extra];
        return index < inline_asm->inputs.length ? &inline_asm->inputs.data[index].value : NULL;
    }
    default:
        return index == 0   ? &instruction->first
               : index == 1 ? &instruction->second
               : index == 2 ? &instruction->third
                            : NULL;
    }
}

/* Verify all blocks in source order, or visit just the optimizer's reachable
 * blocks in reverse postorder. Repeated edges have a single predecessor. */
IrPredecessors ir_predecessors(Arena *arena, const IrFunction *function,
                               const uint32_t *order, uint32_t length) {
    uint32_t count = function->blocks.length;
    uint32_t *seen = arena_alloc(arena, (size_t)count * sizeof *seen);
    IrPredecessors inputs = {0};
    inputs.first = arena_alloc(arena, ((size_t)count + 1) * sizeof *inputs.first);
    for (unsigned pass = 0; pass < 2; pass++) {
        /* Fill backwards so the running end offsets become start offsets. */
        for (uint32_t index = 0; index < length; index++) {
            uint32_t block = pass ? length - index - 1 : index;
            if (order) block = order[block];
            const IrInstruction *end = ir_terminator(&function->blocks.data[block]);
            for (uint32_t edge = 0; edge < ir_successor_count(end); edge++) {
                uint32_t target = ir_successor(function, end, edge);
                if (seen[target] == block + 1) continue;
                seen[target] = block + 1;
                if (pass) inputs.list[--inputs.first[target]] = block;
                else inputs.first[target]++;
            }
        }
        if (pass) break;
        for (uint32_t index = 1; index <= count; index++) inputs.first[index] += inputs.first[index - 1];
        inputs.list = arena_alloc(arena, (size_t)inputs.first[count] * sizeof *inputs.list);
        memset(seen, 0, (size_t)count * sizeof *seen);
    }
    return inputs;
}

void ir_renumber_blocks(IrFunction *function, const uint32_t *new_index) {
    uint32_t block, index, item;
    for (block = 0; block < function->blocks.length; block++) /* complete or not: the parser */
        for (index = 0; index < function->blocks.data[block].instructions.length; index++) {
            IrInstruction *instruction = &function->blocks.data[block].instructions.data[index];
            int opcode = instruction->opcode;
            if (opcode == IR_OP_JMP || opcode == IR_OP_BR || opcode == IR_OP_SWITCH)
                instruction->second = new_index[instruction->second];
            if (opcode == IR_OP_BR) instruction->third = new_index[instruction->third];
            if (opcode != IR_OP_SWITCH && opcode != IR_OP_PHI) continue;
            for (item = 0; item < instruction->count; item++) {
                uint32_t *target = opcode == IR_OP_PHI
                                       ? &function->incoming.data[instruction->extra + item].block
                                       : &function->cases.data[instruction->extra + item].block;
                *target = new_index[*target];
            }
        }
}

const char *ir_unique_name(Arena *arena, Map *names, const char *base) {
    size_t length = strlen(base), digits;
    const size_t suffix_size = sizeof "4294967295"; /* decimal uint32_t plus the terminator */
    char *key = arena_alloc(arena, 1 + length + 1 + suffix_size);
    char *name = key + 1;
    uint32_t suffix;

    /* Share the base bytes between the counter key "\0base" and "base.N".
     * The leading zero from the arena keeps counters distinct from IR names. */
    memcpy(name, base, length);
    suffix = map_get(names, key, length + 1);
    name[length] = '.';
    do {
        digits = (size_t)snprintf(name + length + 1, suffix_size, "%u", (unsigned)++suffix);
    } while (map_get(names, name, length + 1 + digits));
    map_put(arena, names, name, length + 1 + digits, 1);
    map_put(arena, names, key, length + 1, suffix);
    return name;
}

const IrSymbol *ir_named_symbol(const IrModule *module, const char *name) {
    uint32_t index = map_get(&module->symbol_names, name, strlen(name));
    return index ? &module->symbols.data[index - 1] : NULL;
}

IrOperand ir_add_constant(IrModule *module, const IrConstant *constant) {
    VECTOR_PUSH(&module->arena, module->constants, *constant);
    return IR_CONSTANT_BIT | (module->constants.length - 1);
}

IrOperand ir_zero_constant(IrModule *module, IrType type) {
    IrConstant constant = {0};
    constant.kind = ir_type_is_float(type) ? IR_CONSTANT_FLOAT
                    : type == IR_PTR       ? IR_CONSTANT_NULL
                    : type == IR_I1        ? IR_CONSTANT_BOOL
                                           : IR_CONSTANT_INT;
    return ir_add_constant(module, &constant);
}

IrType ir_new_type(IrModule *module, const IrTypeInfo *type_info) {
    VECTOR_PUSH(&module->arena, module->types, *type_info);
    return module->types.length - 1;
}

/* Integers and arrays are found by a byte key instead of scanning all types. */
static IrType ir_intern_type(IrModule *module, const IrTypeInfo *type_info) {
    uint32_t key[] = {type_info->kind,
                      type_info->kind == IR_KIND_INT ? type_info->bits : type_info->element,
                      (uint32_t)type_info->count, (uint32_t)(type_info->count >> 32)};
    MapSlot *slot = map_intern(&module->arena, &module->type_keys, key, sizeof key);
    if (!slot->value) slot->value = ir_new_type(module, type_info);
    return slot->value;
}

IrType ir_int_type(IrModule *module, uint32_t bits) {
    switch (bits) {
    case 1: return IR_I1;
    case 8: return IR_I8;
    case 32: return IR_I32;
    case 64: return IR_I64;
    }
    return ir_intern_type(module, &(IrTypeInfo){.kind = IR_KIND_INT, .bits = bits});
}

IrType ir_array_type(IrModule *module, IrType element, uint64_t count) {
    IrTypeInfo array = {.kind = IR_KIND_ARRAY, .element = element, .count = count};
    return ir_intern_type(module, &array);
}

IrModule *ir_module_new(void) {
    static const IrTypeInfo builtin[IR_BUILTIN_COUNT] = {
        [IR_VOID] = {.kind = IR_KIND_VOID},
        [IR_ISIZE] = {.kind = IR_KIND_ISIZE},
        [IR_F32] = {.kind = IR_KIND_F32},
        [IR_F64] = {.kind = IR_KIND_F64},
        [IR_PTR] = {.kind = IR_KIND_PTR},
        [IR_I1] = {.kind = IR_KIND_INT, .bits = 1},
        [IR_I8] = {.kind = IR_KIND_INT, .bits = 8},
        [IR_I32] = {.kind = IR_KIND_INT, .bits = 32},
        [IR_I64] = {.kind = IR_KIND_INT, .bits = 64},
        [IR_STR] = {.kind = IR_KIND_STRUCT, .field_count = 2, .name = "str"},
        [IR_VALIST] = {.kind = IR_KIND_VALIST, .name = "va_list"}
    };
    Arena arena = {0};
    IrModule *module = arena_alloc(&arena, sizeof *module);
    IrType *fields;
    module->arena = arena;
    for (uint32_t index = 0; index < IR_BUILTIN_COUNT; index++) {
        ir_new_type(module, &builtin[index]);
        const char *name = builtin[index].name;
        if (name) map_put(&module->arena, &module->type_names, name, strlen(name), index);
    }
    fields = arena_alloc(&module->arena, 2 * sizeof *fields);
    fields[0] = IR_PTR;
    fields[1] = IR_ISIZE;
    module->types.data[IR_STR].fields = fields;
    return module;
}

void ir_module_free(IrModule *module) {
    Arena arena;
    if (!module) return;
    arena = module->arena; /* the structure itself lives in the arena too */
    arena_free(&arena);
}

void ir_print_type(const IrModule *module, Buffer *buffer, IrType type) {
    const IrTypeInfo *type_info = &module->types.data[type];
    switch (type_info->kind) {
    case IR_KIND_VOID: buffer_string(buffer, "void"); break;
    case IR_KIND_INT: buffer_printf(buffer, "i%u", (unsigned)type_info->bits); break;
    case IR_KIND_ISIZE: buffer_string(buffer, "isize"); break;
    case IR_KIND_F32: buffer_string(buffer, "f32"); break;
    case IR_KIND_F64: buffer_string(buffer, "f64"); break;
    case IR_KIND_PTR: buffer_string(buffer, "ptr"); break;
    case IR_KIND_ARRAY:
        buffer_printf(buffer, "[%llu x ", (unsigned long long)type_info->count);
        ir_print_type(module, buffer, type_info->element);
        buffer_string(buffer, "]");
        break;
    default: buffer_printf(buffer, ":%s", type_info->name); break;
    }
}

bool ir_opcode_may_ignore_result(int opcode) {
    return opcode == IR_OP_CALL || opcode == IR_OP_ASM ||
           (opcode >= IR_OP_ATOMIC_ADD && opcode <= IR_OP_CMPXCHG);
}

/* Mark the layout interval spanned by each backwards edge. This only guides
 * cost estimates. A jump can span blocks outside the actual loop. */
uint32_t *ir_loop_ends(const IrFunction *function, Arena *arena) {
    uint32_t block, edge;
    uint32_t *ends = arena_alloc(arena, (size_t)function->blocks.length * sizeof *ends);
    for (block = 0; block < function->blocks.length; block++) {
        const IrInstruction *end = ir_terminator(&function->blocks.data[block]);
        for (edge = 0; edge < ir_successor_count(end); edge++) {
            uint32_t target = ir_successor(function, end, edge);
            if (target <= block) ends[target] = block + 1;
        }
    }
    for (block = 1; block < function->blocks.length; block++)
        if (ends[block] < ends[block - 1]) ends[block] = ends[block - 1];
    return ends;
}

bool ir_entry_runs_once(const IrFunction *function) {
    uint32_t block_index, successor_index;
    for (block_index = 0; block_index < function->blocks.length; block_index++) {
        const IrInstruction *terminator = ir_terminator(&function->blocks.data[block_index]);
        for (successor_index = 0; successor_index < ir_successor_count(terminator); successor_index++)
            if (ir_successor(function, terminator, successor_index) == 0) return false;
    }
    return true;
}

void ir_add_item(IrModule *module, bool is_type, uint32_t index) {
    IrItem item;
    item.is_type = is_type;
    item.index = index;
    VECTOR_PUSH(&module->arena, module->items, item);
}
