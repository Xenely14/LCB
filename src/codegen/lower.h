/* Function state and shared instruction selection. */
#ifndef LOWER_H
#define LOWER_H

#include "codegen.h"

typedef struct PhiMove {
    struct PhiMove *next;
    IrOperand result, value;
} PhiMove;

/* Conditional branches keep the exit copies separate for fused loop tests. */
typedef struct { PhiMove *first, *second; } PhiEdges;

typedef struct {
    uint32_t *registers; /* one intermediate register per phi result */
    PhiEdges *inputs;    /* transfers grouped by predecessor block */
} PhiMoves;

typedef struct {
    const IrInstruction *quotient, *remainder;
    bool is_signed;
} Division;

typedef struct { uint32_t lo, hi; } WideReg;
typedef struct { WideReg quotient, remainder; } WideDivision;

typedef struct {
    const char *label;
    uint64_t value;
    IrType type;
    uint32_t reg;
} Arm64Literal;

typedef struct {
    Compiler *compiler;
    const IrSymbol *symbol;
    const IrFunction *function;
    MirFunction *machine;
    uint32_t block, line;
    int word_size;
    uint32_t result_pointer; /* Indirect aggregate result or MIR_NO_REG. */
    uint32_t *block_starts;
    uint32_t *local_registers;
    PhiMoves phis;
    uint32_t *use_counts;
    const struct LowerOps *ops;
    bool in_loop; /* layout hint when the target supplies loop ends */

    union {
        struct {
            uint32_t *definition_counts;
            int64_t *local_slots;
            /* i386 keeps x87 values and their phi temporaries in frame slots. */
            const struct X86_32Abi *abi32;
            uint32_t got_pointer, stack_bytes;
            int64_t *float_phi_slots;
            const struct X86Abi *abi;
            MirOperand *addresses; /* Cached frame slots and folded addresses on x86-64. */
            uint32_t *address_blocks; /* one-based block, 0 if unused, UINT32_MAX if ineligible */
            int64_t vararg_area;
            uint32_t named_ints, named_floats;
            uint64_t named_stack;
        } x86;
        struct {
            int64_t variadic_gp_slot, variadic_fp_slot; /* MIR_FRAME offsets of register saves. */
            int64_t variadic_stack_offset; /* First unnamed stack argument. */
            int32_t variadic_gr_offs, variadic_vr_offs;
            Arm64Literal literals[8];
            unsigned literal_count;
        } arm64;
        int64_t first_variadic_argument; /* RV64 offset from the incoming stack pointer. */
    };
} Lowering;

typedef struct LowerOps {
    uint32_t (*value)(Lowering *, IrOperand, IrType);
    int copy, fcopy;
    /* A zero input commits a phi temporary to its destination. */
    void (*move_phi)(Lowering *, IrOperand result, IrOperand input);

    /* Binary instructions can take a register or a target-legal immediate. */
    uint32_t (*word)(Lowering *, uint64_t);
    uint32_t (*extend_word)(Lowering *, uint32_t, uint32_t, bool);
    uint32_t (*binary)(Lowering *, int opcode, int width, uint32_t left, MirOperand right);
    uint32_t (*bit_operation)(Lowering *, int, uint32_t, uint32_t);
    uint32_t (*select_count)(Lowering *, uint32_t, uint32_t, uint32_t);
    int lea, jump, branch; /* branch uses condition flags on x86 and AArch64. */
    int add, sub, mul, bit_and, bit_or, bit_xor, shl, shr, sar;

    WideReg (*widen)(Lowering *, const IrInstruction *, bool);
    WideReg (*add_sub)(Lowering *, bool, WideReg, WideReg);
    /* When present, read the flags left by the last word of add_sub. */
    uint32_t (*flag_value)(Lowering *, int);
    int overflow, carry, borrow;
    void (*divide_scalar)(Lowering *, const IrInstruction *, Division);
    void (*divide_words)(Lowering *, const IrInstruction *, uint32_t bits, Division);
    WideDivision (*divide_pair)(Lowering *, WideReg, WideReg, Division);
    /* One-word hardware division on AArch64 and RV64, optional multiply-subtract. */
    int udiv, msub;
    void (*branch_zero)(Lowering *, uint32_t, uint32_t, uint32_t);
    /* MIR_NO_REG as the adjacent word requests a plain shift. */
    uint32_t (*shift_word)(Lowering *, int, uint32_t, uint32_t, MirOperand);
    /* May update the last pair in place, low word first. */
    WideReg (*select_bit)(Lowering *, uint32_t, uint32_t, WideReg, WideReg);
    MirOperand (*address)(Lowering *, IrOperand);
    int load, store;
    uint32_t (*test_word)(Lowering *, uint32_t, bool);
    uint32_t (*order)(Lowering *, int, WideReg, WideReg);
    /* Return the upper word and optionally write the lower word. */
    uint32_t (*multiply_high)(Lowering *, uint32_t, uint32_t, bool, uint32_t *);
} LowerOps;

typedef struct {
    const MirTarget *machine;
    uint32_t register_count;
    int text_opcode;
    uint64_t reserved;
    int (*parse)(const char *);
    void (*print)(Lowering *, Buffer *, int, IrType);
    void (*move)(Lowering *, uint32_t, uint32_t, IrType);
    bool intel_syntax;
} AsmTarget;

typedef void (*LowerInstruction)(Lowering *, const IrInstruction *, bool);
/* Return the number of instructions consumed, or zero for normal lowering. */
typedef uint32_t (*CombineInstructions)(Lowering *, uint32_t, const IrInstruction *, uint32_t);

void lower_asm(Lowering *lowering, const IrInstruction *instruction, const AsmTarget *target);
void lower_init(Lowering *lowering, Compiler *compiler, const IrSymbol *symbol,
                MirFunction *machine, const LowerOps *ops);
void lower_blocks(Lowering *lowering, const uint32_t *loop_ends,
                  LowerInstruction lower_instruction, CombineInstructions combine);
enum { COUNT_USES = 1, COUNT_DEFINITIONS = 2, TRACK_ADDRESSES = 4 };
void lower_count_locals(Lowering *lowering, unsigned flags);
void lower_phi_moves(Lowering *lowering, const PhiMove *moves);
static inline void lower_phi_inputs(Lowering *lowering, uint32_t from) {
    if (!lowering->phis.inputs) return;
    PhiEdges edges = lowering->phis.inputs[from];
    lower_phi_moves(lowering, edges.first);
    lower_phi_moves(lowering, edges.second);
}
uint32_t lower_popcount(Lowering *lowering, uint32_t value, int width);
uint32_t lower_bits(Lowering *lowering, IrType type);
static inline int lower_width(Lowering *lowering, IrType type) {
    return lower_bits(lowering, type) <= 32 ? 4 : 8;
}
void lower_copy(Lowering *lowering, uint32_t destination, uint32_t source);
uint32_t lower_extended(Lowering *lowering, IrOperand operand, IrType type, bool sign);
void lower_reg_float(Lowering *lowering, const IrInstruction *instruction, int opcode);
void lower_float_flags(Lowering *lowering, const IrInstruction *instruction, int opcode);
static inline bool lower_reverse_float(int opcode) {
    return opcode == IR_OP_FLT || opcode == IR_OP_FLE;
}
typedef void (*DynamicAlloca)(Lowering *, uint32_t result, uint32_t size, uint64_t align);
/* Return the frame slot for a fixed allocation, zero otherwise. */
int64_t lower_alloca(Lowering *lowering, const IrInstruction *instruction, bool in_entry,
                     DynamicAlloca allocate);
uint32_t lower_frame_address(Lowering *lowering, int64_t slot);
uint32_t lower_struct_address(Lowering *lowering, IrType type);
void lower_memory_arguments(Lowering *lowering, const IrInstruction *instruction, uint32_t arguments[3]);

void lower_jump(Lowering *lowering, int64_t target);
void lower_flag_branch(Lowering *lowering, int condition, int64_t if_true, int64_t otherwise);
typedef void (*CaseBranch)(Lowering *, uint32_t value, uint32_t bits, uint64_t low,
                           uint64_t span, int64_t target);
void lower_switch(Lowering *lowering, const IrInstruction *instruction,
                  uint32_t word_bits, CaseBranch branch);
void lower_branch_out(Lowering *lowering, int condition, int64_t if_true);
bool lower_comparison_branch(Lowering *lowering, uint32_t block, const IrInstruction *first,
                             uint32_t remaining, int (*compare)(Lowering *, const IrInstruction *));

static inline void set_result(Lowering *lowering, const IrInstruction *instruction, uint32_t value) {
    if (instruction->result)
        lower_copy(lowering, lowering->local_registers[instruction->result], value);
}

static inline bool lower_scalar_comparison(const Lowering *lowering, const IrInstruction *instruction) {
    return ir_is_comparison(instruction->opcode) && instruction->result &&
           !wide_integer_bits(lowering->compiler, instruction->type);
}

static inline bool lower_selects(const Lowering *lowering, const IrInstruction *select, IrOperand condition) {
    return select->opcode == IR_OP_SELECT && select->first == condition &&
           !wide_integer_bits(lowering->compiler, select->type);
}

/* Move arithmetic ahead of a comparison only if it preserves both inputs
 * and the condition. The caller checks that the condition feeds only selects. */
static inline bool lower_can_delay_comparison(const IrInstruction *comparison, const IrInstruction *next) {
    return (next->opcode == IR_OP_ADD || next->opcode == IR_OP_SUB) &&
           next->result != comparison->result && next->result != comparison->first &&
           next->result != comparison->second;
}

static inline int lower_class(IrType type) { return ir_type_is_float(type) ? MIR_FLOAT : MIR_INT; }

static inline uint32_t lower_new_reg(Lowering *lowering, int reg_class) {
    return mir_new_reg(lowering->machine, reg_class);
}

static inline uint32_t lower_new_block(Lowering *lowering) {
    return mir_new_block(lowering->machine);
}

static inline MirInstruction *lower_emit(Lowering *lowering, int opcode, int width,
                                        MirOperand destination, MirOperand source) {
    return mir_emit(lowering->machine, lowering->block, opcode, width, destination, source);
}

/* Two-address arithmetic overwrites the left input. The allocator
 * can coalesce this copy when the original value dies here. */
static inline uint32_t lower_two_address(Lowering *lowering, int opcode, int width,
                                         uint32_t left, MirOperand right) {
    uint32_t result = lower_new_reg(lowering, MIR_INT);
    lower_copy(lowering, result, left);
    lower_emit(lowering, opcode, width, mir_reg(result), right);
    return result;
}

/* AArch64 and RV64 can name both inputs independently of the result. */
static inline uint32_t lower_binary_operand(Lowering *lowering, int opcode, int width,
                                            uint32_t left, MirOperand right) {
    uint32_t result = lower_new_reg(lowering, mir_class(lowering->machine, left));
    lower_emit(lowering, opcode, width, mir_reg_pair(result, left), right);
    return result;
}

static inline uint32_t lower_binary_reg(Lowering *lowering, int opcode, int width,
                                        uint32_t left, uint32_t right) {
    return lower_binary_operand(lowering, opcode, width, left, mir_reg(right));
}

static inline uint32_t lower_immediate(Lowering *lowering, int opcode, int width,
                                       uint32_t left, int64_t value) {
    return lower_binary_operand(lowering, opcode, width, left, mir_immediate(value));
}

static inline MirInstruction *lower_emit0(Lowering *lowering, int opcode, int width) {
    MirOperand none = {0};
    return lower_emit(lowering, opcode, width, none, none);
}

#endif
