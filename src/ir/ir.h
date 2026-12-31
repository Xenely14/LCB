/* Internal representation of the IR.
 *
 * Rules: objects refer to each other by array index, not by pointer.
 * Everything comes from the module arena and is released at once. */
#ifndef IR_H
#define IR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../backend.h"

IrTarget ir_host_target(void); /* -1 when the host has no native target. */
const char *ir_target_name(IrTarget target);
bool ir_parse_target(const char *name, IrTarget *target);

static inline bool ir_target_is_x64_elf(IrTarget target) {
    return target == IR_TARGET_X86_64_LINUX || target == IR_TARGET_X86_64_FREEBSD ||
           target == IR_TARGET_X86_64_NETBSD || target == IR_TARGET_X86_64_OPENBSD;
}

static inline bool ir_target_is_macos(IrTarget target) {
    return target == IR_TARGET_X86_64_MACOS || target == IR_TARGET_AARCH64_MACOS;
}

static inline bool ir_target_is_arm64(IrTarget target) {
    return target == IR_TARGET_AARCH64_LINUX || target == IR_TARGET_AARCH64_MACOS ||
           target == IR_TARGET_AARCH64_WINDOWS;
}

static inline bool ir_target_is_win32(IrTarget target) {
    return target == IR_TARGET_X86_32_WINDOWS || target == IR_TARGET_X86_32_WINDOWS_GNU;
}

static inline bool ir_target_is_windows(IrTarget target) {
    return target == IR_TARGET_X86_64_WINDOWS || target == IR_TARGET_AARCH64_WINDOWS || ir_target_is_win32(target);
}

static inline uint32_t ir_target_pointer_bits(IrTarget target) {
    return target == IR_TARGET_X86_32_LINUX || ir_target_is_win32(target) ? 32 : 64;
}

static inline uint64_t round_up(uint64_t value, uint64_t alignment) {
    if (alignment <= 1) return value;
    return (value + alignment - 1) / alignment * alignment;
}

static inline unsigned alignment_power(uint64_t alignment) {
    unsigned power = 0;
    for (; alignment > 1; alignment >>= 1) power++;
    return power;
}

/* ---------------- memory, strings, tables ---------------- */

typedef struct ArenaChunk ArenaChunk;
typedef struct {
    ArenaChunk *head;
} Arena;

void *arena_alloc(Arena *arena, size_t size); /* zeroed memory */
void *arena_array(Arena *arena, size_t count, size_t element_size);
void *arena_grow(Arena *arena, void *data, uint32_t length, uint32_t *capacity,
                 size_t element_size);
char *arena_strndup(Arena *arena, const char *text, size_t length);
char *arena_concat(Arena *arena, const char *first, const char *second);
char *arena_printf(Arena *arena, const char *format, ...);
void arena_free(Arena *arena);

/* A growable array in an arena. These are the only function-like macros in the project.
 * The item given to VECTOR_PUSH must be a ready value: no calls that change the same array. */
enum { VECTOR_INITIAL_CAPACITY = 8 };
#define VECTOR(T)                                                                                  \
    struct {                                                                                       \
        T *data;                                                                                   \
        uint32_t length, capacity;                                                                 \
    }
#define VECTOR_PUSH(arena, v, item)                                                                \
    ((v).data = arena_grow((arena), (v).data, (v).length, &(v).capacity, sizeof *(v).data),        \
     (v).data[(v).length++] = (item))
/* Start an empty vector when an input table already gives its upper bound. */
#define VECTOR_INIT(arena, v, count)                                                               \
    ((v).data = arena_array((arena), (v).capacity = (count), sizeof *(v).data))

/* Hash table "byte string -> number". Zero means "absent". */
typedef struct {
    const char *key;
    uint32_t length;
    uint32_t value;
} MapSlot;

enum { MAP_INITIAL_CAPACITY = 16 };

typedef struct {
    MapSlot *slots;
    uint32_t capacity;
    uint32_t count;
} Map;

void map_reserve(Arena *arena, Map *map, uint32_t count);
uint32_t map_get(const Map *map, const char *key, size_t length);
/* The slot lasts until the next insertion. A missing key is copied into
 * storage if supplied, otherwise the caller keeps the key alive. */
MapSlot *map_insert(Arena *arena, Map *map, const void *key, size_t length, Arena *storage);
MapSlot *map_intern(Arena *arena, Map *map, const void *key, size_t length);
/* Names passed to map_name and keys passed to map_put must outlive the table. */
MapSlot *map_name(Arena *arena, Map *map, const char *name);
void map_put(Arena *arena, Map *map, const char *key, size_t length, uint32_t value);

/* Growable byte buffer. The trailing NUL is excluded from length. */
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} Buffer;

char *buffer_extend(Buffer *buffer, size_t length);
void buffer_put(Buffer *buffer, const void *bytes, size_t length);
void buffer_zero(Buffer *buffer, size_t count);
void buffer_align(Buffer *buffer, size_t alignment);
void buffer_string(Buffer *buffer, const char *text);
void buffer_printf(Buffer *buffer, const char *format, ...);

/* Truncate or sign-extend the low bits without a signed shift. */
static inline uint64_t ir_truncate(uint64_t value, uint32_t bits) {
    return bits >= 64 ? value : value & ((UINT64_C(1) << bits) - 1);
}

static inline uint64_t ir_extend(uint64_t value, uint32_t bits, bool sign) {
    if (bits >= 64) return value;
    uint64_t top = sign && bits ? UINT64_C(1) << (bits - 1) : 0;
    return (ir_truncate(value, bits) ^ top) - top;
}

/* ---------------- 128-bit integers ---------------- */

/* Our own pair instead of __int128, which MSVC lacks. */
typedef struct {
    uint64_t low;
    uint64_t high;
} Int128;

Int128 int128_negate(Int128 value);
Int128 int128_subtract(Int128 left, Int128 right);
Int128 int128_shift_right(Int128 value, uint32_t shift);
Int128 int128_truncate(Int128 value, uint32_t bits);
int int128_compare(Int128 left, Int128 right); /* unsigned comparison */
bool int128_fits(Int128 value, bool negative, uint32_t bits);
void int128_print(Buffer *buffer, Int128 value, bool negative);

/* ---------------- types ---------------- */

typedef uint32_t IrType;

enum {
    IR_KIND_VOID,
    IR_KIND_INT,
    IR_KIND_ISIZE,
    IR_KIND_F32,
    IR_KIND_F64,
    IR_KIND_PTR,
    IR_KIND_ARRAY,
    IR_KIND_STRUCT,
    IR_KIND_UNION,
    IR_KIND_OPAQUE,
    IR_KIND_VALIST
};

/* Indices of the built-in types in IrModule.types. */
enum {
    IR_VOID,
    IR_ISIZE,
    IR_F32,
    IR_F64,
    IR_PTR,
    IR_I1,
    IR_I8,
    IR_I32,
    IR_I64,
    IR_STR,
    IR_VALIST,
    IR_BUILTIN_COUNT
};

#define IR_MAX_INT_BITS 65535u

typedef struct {
    uint8_t kind;
    uint8_t packed;
    uint32_t bits;  /* INT */
    IrType element; /* ARRAY */
    uint64_t count; /* ARRAY */
    uint64_t size;  /* OPAQUE */
    uint32_t align; /* explicit alignment, 0 means natural */
    IrType *fields; /* STRUCT, UNION */
    uint32_t field_count;
    const char *name; /* without ':' */
} IrTypeInfo;

/* ---------------- constants and references ---------------- */

enum {
    IR_CONSTANT_INT,
    IR_CONSTANT_BOOL,
    IR_CONSTANT_FLOAT,
    IR_CONSTANT_NULL,
    IR_CONSTANT_SYMBOL,
    IR_CONSTANT_SIZEOF,
    IR_CONSTANT_ALIGNOF,
    IR_CONSTANT_OFFSETOF,
    IR_CONSTANT_C_STRING,
    IR_CONSTANT_STR,
    IR_CONSTANT_COUNT
};

typedef struct {
    uint8_t kind;
    uint8_t negative;   /* the integer was written with a minus sign */
    IrType type;        /* SIZEOF, ALIGNOF, OFFSETOF */
    uint32_t index;     /* SYM: symbol index; OFFSETOF: field index */
    uint32_t length;    /* string length */
    Int128 value;       /* INT, BOOL */
    double float_value; /* FLOAT */
    const char *text;   /* CSTR, SSTR */
} IrConstant;

/* An operand: a local value (index >= 1) or a constant (top bit set). */
typedef uint32_t IrOperand;

#define IR_NONE 0u
#define IR_CONSTANT_BIT 0x80000000u

static inline bool ir_is_constant(IrOperand operand) { return (operand & IR_CONSTANT_BIT) != 0; }
static inline uint32_t ir_operand_index(IrOperand operand) { return operand & ~IR_CONSTANT_BIT; }

/* ---------------- instructions ---------------- */

enum {
    IR_OP_ADD,
    IR_OP_SUB,
    IR_OP_MUL,
    IR_OP_SDIV,
    IR_OP_UDIV,
    IR_OP_SREM,
    IR_OP_UREM,
    IR_OP_SMULH,
    IR_OP_UMULH,
    IR_OP_SADDOF,
    IR_OP_UADDOF,
    IR_OP_SSUBOF,
    IR_OP_USUBOF,
    IR_OP_SMULOF,
    IR_OP_UMULOF,
    IR_OP_AND,
    IR_OP_OR,
    IR_OP_XOR,
    IR_OP_SHL,
    IR_OP_LSHR,
    IR_OP_ASHR,
    IR_OP_FADD,
    IR_OP_FSUB,
    IR_OP_FMUL,
    IR_OP_FDIV,
    IR_OP_FNEG,
    IR_OP_CTZ,
    IR_OP_CLZ,
    IR_OP_POPCOUNT,
    IR_OP_BSWAP,
    IR_OP_EQ,
    IR_OP_NE,
    IR_OP_SLT,
    IR_OP_SLE,
    IR_OP_SGT,
    IR_OP_SGE,
    IR_OP_ULT,
    IR_OP_ULE,
    IR_OP_UGT,
    IR_OP_UGE,
    IR_OP_FEQ,
    IR_OP_FNE,
    IR_OP_FLT,
    IR_OP_FLE,
    IR_OP_FGT,
    IR_OP_FGE,
    IR_OP_FORD,
    IR_OP_FUNO,
    IR_OP_COPY,
    IR_OP_SELECT,
    IR_OP_ZEXT,
    IR_OP_SEXT,
    IR_OP_TRUNC,
    IR_OP_FPEXT,
    IR_OP_FPTRUNC,
    IR_OP_FPTOSI,
    IR_OP_FPTOUI,
    IR_OP_SITOFP,
    IR_OP_UITOFP,
    IR_OP_PTRTOINT,
    IR_OP_INTTOPTR,
    IR_OP_BITCAST,
    IR_OP_ALLOCA,
    IR_OP_LOAD,
    IR_OP_STORE,
    IR_OP_MEMCPY,
    IR_OP_MEMMOVE,
    IR_OP_MEMSET,
    IR_OP_FIELDPTR,
    IR_OP_ELEMPTR,
    IR_OP_PTRADD,
    IR_OP_TLSADDR,
    IR_OP_ATOMIC_LOAD,
    IR_OP_ATOMIC_STORE,
    IR_OP_ATOMIC_ADD,
    IR_OP_ATOMIC_SUB,
    IR_OP_ATOMIC_AND,
    IR_OP_ATOMIC_OR,
    IR_OP_ATOMIC_XOR,
    IR_OP_ATOMIC_XCHG,
    IR_OP_CMPXCHG,
    IR_OP_FENCE,
    IR_OP_CALL,
    IR_OP_VASTART,
    IR_OP_VAARG,
    IR_OP_ASM,
    IR_OP_PHI,
    IR_OP_JMP,
    IR_OP_BR,
    IR_OP_SWITCH,
    IR_OP_RET,
    IR_OP_TRAP,
    IR_OP_UNREACHABLE,
    IR_OP_COUNT
};

/* Description of an instruction, shared by the parser, printer and verifier. */
typedef struct {
    const char *name;
    const char *syntax;        /* order of the written operands, see the table in ir.c */
    char type_class;           /* required type class: i, f, x (scalar), n (i or ptr), 0 */
    const char *operand_types; /* types of operands a, b, c: T, p (ptr), s (isize), 1, 8 */
    char result_kind;          /* result type: T, 1, p, t (taken from "to"), - (none) */
} IrOpcodeInfo;

extern const IrOpcodeInfo ir_opcodes[IR_OP_COUNT];

#define IR_FLAG_VOLATILE 1u /* load, store */
#define IR_FLAG_VARIADIC 2u /* call: has "..." */
#define IR_FLAG_SEXT 4u     /* call: the result is sext */
#define IR_FLAG_ZEXT 8u     /* call: the result is zext */

typedef struct {
    uint16_t opcode;
    uint8_t flags;
    uint8_t mode; /* CALL: calling convention; atomics: memory order */
    IrType type;  /* the type written after the instruction name */
    IrOperand result;
    IrOperand first;  /* CALL: the callee */
    IrOperand second; /* CALL: env; JMP/BR/SWITCH: block index */
    IrOperand third;  /* BR: the "else" block; CALL: number of arguments before "..." */
    uint32_t extra;   /* CAST: result type; LOAD/STORE/ALLOCA: alignment;
                         FIELDPTR: field; CALL/SWITCH/PHI: start of the list; ASM: index */
    uint32_t count;   /* list length */
    uint32_t line;
} IrInstruction;

enum {
    IR_ORDER_RELAXED,
    IR_ORDER_ACQUIRE,
    IR_ORDER_RELEASE,
    IR_ORDER_ACQREL,
    IR_ORDER_SEQCST,
    IR_ORDER_COUNT
};
enum {
    IR_CONVENTION_C,
    IR_CONVENTION_FAST,
    IR_CONVENTION_SYSV64,
    IR_CONVENTION_WIN64,
    IR_CONVENTION_CDECL,
    IR_CONVENTION_STDCALL,
    IR_CONVENTION_FASTCALL,
    IR_CONVENTION_THISCALL,
    IR_CONVENTION_COUNT
};
enum { IR_EXTENSION_NONE, IR_EXTENSION_SEXT, IR_EXTENSION_ZEXT };

/* Explicit ABIs that can be requested on this target. The internal fast
 * convention is available to ordinary functions only. */
static inline bool ir_target_supports_convention(IrTarget target, uint8_t cc) {
    switch (cc) {
    case IR_CONVENTION_C: case IR_CONVENTION_FAST:
        return true;
    case IR_CONVENTION_SYSV64: case IR_CONVENTION_WIN64:
        return ir_target_is_x64_elf(target) || target == IR_TARGET_X86_64_WINDOWS ||
               target == IR_TARGET_X86_64_MACOS;
    case IR_CONVENTION_CDECL: case IR_CONVENTION_STDCALL:
    case IR_CONVENTION_FASTCALL: case IR_CONVENTION_THISCALL:
        return ir_target_is_win32(target) || target == IR_TARGET_X86_32_LINUX;
    default: return false;
    }
}

extern const char *const ir_order_names[IR_ORDER_COUNT];
extern const char *const ir_convention_names[IR_CONVENTION_COUNT];

/* ---------------- functions ---------------- */

typedef struct {
    IrType type;
    uint8_t extension;
    bool valist; /* the argument was written as valist */
    IrOperand value;
} IrArgument;

typedef struct {
    Int128 low, high; /* range lo..hi, inclusive */
    uint8_t low_negative, high_negative;
    uint32_t block;
} IrCase;

static inline Int128 ir_case_span(const IrCase *entry, uint32_t bits) {
    return int128_truncate(int128_subtract(entry->high, entry->low), bits);
}

typedef struct {
    uint32_t block;
    IrOperand value;
} IrIncoming;

typedef struct {
    const char *reg;
    IrType type;
    IrOperand value;
} IrAsmInput;

typedef struct {
    const char *text;
    uint32_t length;
    const char *output; /* result register or NULL */
    VECTOR(IrAsmInput) inputs;
    VECTOR(const char *) clobbers;
} IrAsm;

typedef struct {
    const char *name;
    VECTOR(IrInstruction) instructions;
    uint32_t line;
    bool defined; /* the label appeared in the text */
} IrBlock;

typedef struct {
    const char *name;
    IrType type; /* filled in by ir_verify */
    uint32_t line;
} IrLocal;

typedef struct {
    IrType type;
    uint8_t extension;
    bool valist;     /* declared as valist */
    IrOperand local; /* IR_NONE for unnamed parameters of an extern function */
} IrParameter;

#define IR_FUNCTION_INLINE 1u
#define IR_FUNCTION_NOINLINE 2u
#define IR_FUNCTION_NORETURN 4u
#define IR_FUNCTION_VARIADIC 8u
#define IR_FUNCTION_ENV 16u
#define IR_FUNCTION_OPTIMIZED 32u /* enables target-dependent instruction selection */
#define IR_FUNCTION_NAKED 64u /* one literal asm body, no compiler-generated frame */

typedef struct {
    IrType return_type;
    uint8_t return_extension;
    uint8_t calling_convention;
    uint32_t flags;
    IrOperand environment;

    VECTOR(IrParameter) parameters;
    VECTOR(IrLocal) locals; /* locals.data[0] is unused: index 0 means "none" */
    VECTOR(IrBlock) blocks; /* blocks.data[0] is the entry block */

    /* variable-length lists of the instructions */
    VECTOR(IrArgument) arguments;
    VECTOR(IrCase) cases;
    VECTOR(IrIncoming) incoming;
    VECTOR(IrAsm) inline_asms;
} IrFunction;

/* ---------------- data and symbols ---------------- */

enum {
    IR_INITIALIZER_VALUE,
    IR_INITIALIZER_STRING,
    IR_INITIALIZER_ARRAY,
    IR_INITIALIZER_STRUCT,
    IR_INITIALIZER_UNION,
    IR_INITIALIZER_ZERO
};

typedef struct IrInitializer IrInitializer;
struct IrInitializer {
    uint8_t kind;
    IrOperand value;  /* VALUE */
    uint64_t offset;  /* VALUE: $sym + N */
    const char *text; /* STRING */
    uint32_t length;
    uint32_t field;              /* UNION */
    VECTOR(IrInitializer) items; /* ARRAY, STRUCT, UNION */
    uint32_t line;
};

enum { IR_SYMBOL_UNKNOWN, IR_SYMBOL_FUNCTION, IR_SYMBOL_DATA };

#define IR_SYMBOL_EXTERN 1u
#define IR_SYMBOL_EXPORT 2u
#define IR_SYMBOL_IMPORT 4u
#define IR_SYMBOL_CONSTANT 8u
#define IR_SYMBOL_TLS 16u
#define IR_SYMBOL_DLLEXPORT 32u

typedef struct {
    const char *name;
    uint8_t kind;
    uint8_t flags;
    uint32_t line;
    uint32_t align;
    const char *section;
    IrType type;                /* data */
    IrInitializer *initializer; /* data; NULL if extern */
    IrFunction *function;       /* function */
} IrSymbol;

static inline bool ir_symbol_exported(const IrSymbol *symbol) {
    return (symbol->flags & (IR_SYMBOL_EXPORT | IR_SYMBOL_DLLEXPORT)) != 0;
}

typedef struct {
    bool is_type;
    uint32_t index;
} IrItem;

struct IrModule {
    Arena arena;
    VECTOR(IrTypeInfo) types;
    VECTOR(IrConstant) constants;
    VECTOR(IrSymbol) symbols;
    VECTOR(IrItem) items; /* declarations in the order of the file */
    Map type_keys;        /* kind and parameters -> index of an integer or array type */
    Map type_names;       /* name -> type index */
    Map symbol_names;     /* name -> symbol index + 1 */
};

static inline const IrConstant *ir_constant(const IrModule *module, IrOperand operand) {
    return &module->constants.data[ir_operand_index(operand)];
}

/* The symbol whose address the operand is, or NULL. */
static inline const IrSymbol *ir_symbol_operand(const IrModule *module, IrOperand operand) {
    if (!ir_is_constant(operand) || ir_constant(module, operand)->kind != IR_CONSTANT_SYMBOL)
        return NULL;
    return &module->symbols.data[ir_constant(module, operand)->index];
}

/* Jump targets of a terminator, as block indices. */
static inline uint32_t ir_successor_count(const IrInstruction *terminator) {
    switch (terminator->opcode) {
    case IR_OP_JMP: return 1;
    case IR_OP_BR: return 2;
    case IR_OP_SWITCH: return terminator->count + 1;
    default: return 0;
    }
}

static inline uint32_t ir_successor(const IrFunction *function, const IrInstruction *terminator,
                                    uint32_t index) {
    if (terminator->opcode == IR_OP_SWITCH)
        return index ? function->cases.data[terminator->extra + index - 1].block
                     : terminator->second;
    return index ? terminator->third : terminator->second;
}

/* Predecessors of block b occupy list[first[b] .. first[b + 1]). */
typedef struct { uint32_t *first, *list; } IrPredecessors;

IrPredecessors ir_predecessors(Arena *arena, const IrFunction *function,
                               const uint32_t *order, uint32_t length);

/* ---------------- common functions ---------------- */

const IrSymbol *ir_named_symbol(const IrModule *module, const char *name);
IrModule *ir_module_new(void);
/* A name derived from base, not yet in names, reserved in it, e.g. "x" -> "x.1". */
const char *ir_unique_name(Arena *arena, Map *names, const char *base);
IrOperand ir_add_constant(IrModule *module, const IrConstant *constant);
IrOperand ir_zero_constant(IrModule *module, IrType type); /* 0, 0.0, false or null */
IrType ir_new_type(IrModule *module, const IrTypeInfo *type_info);
IrType ir_int_type(IrModule *module, uint32_t bits);
IrType ir_array_type(IrModule *module, IrType element, uint64_t count);
void ir_print_type(const IrModule *module, Buffer *buffer, IrType type);

static inline bool ir_type_is_int(const IrModule *module, IrType type) {
    return module->types.data[type].kind == IR_KIND_INT ||
           module->types.data[type].kind == IR_KIND_ISIZE;
}
static inline bool ir_type_is_float(IrType type) { return type == IR_F32 || type == IR_F64; }
static inline bool ir_type_is_aggregate(const IrModule *module, IrType type) {
    return module->types.data[type].kind == IR_KIND_STRUCT ||
           module->types.data[type].kind == IR_KIND_UNION;
}
static inline bool ir_type_is_scalar(const IrModule *module, IrType type) {
    return ir_type_is_int(module, type) || ir_type_is_float(type) || type == IR_PTR;
}

/* Opcode families are contiguous in the instruction table above. */
static inline bool ir_is_comparison(uint16_t opcode) { return opcode >= IR_OP_EQ && opcode <= IR_OP_FUNO; }
static inline bool ir_signed_order(int opcode) { return opcode >= IR_OP_SLT && opcode <= IR_OP_SGE; }
static inline int ir_unsigned_order(int opcode) {
    return ir_signed_order(opcode) ? opcode + (IR_OP_ULT - IR_OP_SLT) : opcode;
}
static inline bool ir_is_cast(uint16_t opcode) { return opcode >= IR_OP_ZEXT && opcode <= IR_OP_BITCAST; }
static inline bool ir_is_terminator(uint16_t opcode) { return opcode >= IR_OP_JMP; }

static inline IrInstruction *ir_terminator(const IrBlock *block) {
    return &block->instructions.data[block->instructions.length - 1];
}

/* A branch back to the entry can execute its instructions again. */
bool ir_entry_runs_once(const IrFunction *function);
/* A block may be in a loop when block < ends[block]. */
uint32_t *ir_loop_ends(const IrFunction *function, Arena *arena);

/* The operands that an instruction reads: index 0, 1, ... until NULL.
 * Unused places hold IR_NONE. */
IrOperand *ir_operand(IrFunction *function, IrInstruction *instruction, uint32_t index);

/* After blocks moved: updates every block index that refers to them. */
void ir_renumber_blocks(IrFunction *function, const uint32_t *new_index);

/* sext/zext of a call result. */
static inline int ir_call_attribute(const IrInstruction *instruction) {
    if (instruction->flags & IR_FLAG_SEXT) return IR_EXTENSION_SEXT;
    return (instruction->flags & IR_FLAG_ZEXT) ? IR_EXTENSION_ZEXT : IR_EXTENSION_NONE;
}

/* call, asm and the atomic read-modify-writes are the only opcodes whose
 * result_kind != '-' but may still be used without a result (a call whose
 * value is deliberately discarded, and so on). */
bool ir_opcode_may_ignore_result(int opcode);

/* Records a type or symbol's declaration order in module->items, which is
 * what ir_compile/ir_compile_object and ir_print actually iterate. */
void ir_add_item(IrModule *module, bool is_type, uint32_t index);

#endif
