/* Shared by code generators: target, type layouts, constant pool. */
#ifndef CODEGEN_H
#define CODEGEN_H

#include "mir.h"

#define FRAME_LIMIT (1u << 30) /* bytes of one stack frame or argument area, any target */

typedef struct {
    uint64_t size;
    uint32_t align;
    bool over_aligned;   /* An explicit alignment exceeds the four-byte Win32 stack word. */
    bool irregular_size; /* This type or a member has a non-power-of-two size. */
    bool single_float;   /* One float or double with no padding. */
} TypeLayout;

/* A constant that needs a place in memory. */
enum { POOL_BITS, POOL_BYTES, POOL_STR };

typedef struct {
    const char *name;
    union {
        uint64_t bits;
        const char *bytes;
        const char *target; /* Label of a string's bytes. */
    };
    uint32_t length; /* Numeric width in bytes, or string length excluding the NUL. */
    uint8_t kind;
} PoolItem;

typedef enum {
    ELF_TLS_DEFAULT, ELF_TLS_INITIAL_EXEC, ELF_TLS_GENERAL_DYNAMIC
} ElfTlsModel;

char *ir_generate(IrModule *module, IrTarget target, ElfTlsModel tls_model, bool native_output,
                  size_t *length, IrError *error);

typedef struct {
    IrModule *module;
    IrTarget target;
    bool windows;
    bool macos;
    bool wide_integer;
    ElfTlsModel tls_model;
    const char *local_prefix, *x86_32_got_thunk;
    bool x86_32_inline_asm;
    Arena arena;
    TypeLayout *layouts; /* indexed by type */
    uint64_t **field_offsets; /* indexed by struct type, then field */
    VECTOR(PoolItem) pool;
    Map float_literals, assembly_sections;
    Buffer assembly; /* assembly text */
    IrError *error;
    bool failed;
} Compiler;

bool mir_allocate_registers(Compiler *compiler, const IrSymbol *symbol,
                            MirFunction *function, const MirTarget *target);
void compile_error(Compiler *compiler, uint32_t line, const char *format, ...);
void expand_wide_float_casts(IrModule *module, IrSymbol *symbol, Arena *scratch);

bool compute_layouts(Compiler *compiler);
uint64_t field_offset(const Compiler *compiler, IrType type, uint32_t field);
bool integer_constant(const Compiler *compiler, IrOperand operand, uint64_t *value);
bool wide_integer_constant(const Compiler *compiler, IrOperand operand, Int128 *value);
bool stack_allocation_size(Compiler *compiler, const IrInstruction *instruction, uint64_t *bytes);

/* Return zero for types handled by the single-register path. */
static inline uint32_t wide_integer_bits(const Compiler *compiler, IrType type) {
    const IrTypeInfo *info = &compiler->module->types.data[type];
    if (info->kind != IR_KIND_INT || info->bits <= ir_target_pointer_bits(compiler->target)) return 0;
    return info->bits;
}

/* Reduce ordering to < and >=, the two forms shared by SLT and borrow
 * chains. After a multiword subtract, zero describes only the high word. */
static inline int lower_order_opcode(int opcode, bool *reverse) {
    int order = ir_unsigned_order(opcode);
    bool strict = order == IR_OP_ULT || order == IR_OP_UGT;
    *reverse = order == IR_OP_UGT || order == IR_OP_ULE;
    if (ir_signed_order(opcode)) return strict ? IR_OP_SLT : IR_OP_SGE;
    return strict ? IR_OP_ULT : IR_OP_UGE;
}

/* Add a constant to the pool and return the name of its label. */
const char *pool_float(Compiler *compiler, double value, uint32_t size);
const char *pool_string(Compiler *compiler, const IrConstant *constant);

/* Appends a symbol name, quoted if necessary. */
void append_asm_name(Buffer *buffer, const char *name);
/* Spells an IR symbol or C runtime function as a linker symbol. */
const IrSymbol *runtime_import(const Compiler *compiler, const char *name);
const char *asm_symbol_name(Compiler *compiler, const char *name);
const char *asm_import_name(Compiler *compiler, const char *name);
const char *openbsd_emutls_name(Compiler *compiler, const IrSymbol *symbol, bool initializer);

/* Assembly directives shared by all targets. */
void emit_block_label(Compiler *compiler, uint32_t function, uint32_t block);
void emit_function_start(Compiler *compiler, const IrSymbol *symbol);
void emit_function_end(Compiler *compiler, const IrSymbol *symbol);

void x86_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index);
void arm64_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index);
void riscv64_function(Compiler *compiler, const IrSymbol *symbol, uint32_t index);
void x86_32_emit_got_thunk(Compiler *compiler);

#endif
