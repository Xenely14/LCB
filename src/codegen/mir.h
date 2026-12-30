/* Machine IR: processor instructions over virtual registers.
 *
 * Instruction selection builds it from the IR, register allocation replaces
 * virtual registers with real ones, then it is printed as assembly. The
 * allocator knows nothing about the processor: it only needs the instruction
 * table (who reads and writes the operands) and a register description
 * (MirTarget). */
#ifndef MIR_H
#define MIR_H

#include "ir/ir.h"

/* Registers: 0..31 integer, 32..63 floating point, virtual ones after that. 32 of each
 * is more than x86-64 has (it uses 16 and leaves the rest of the range simply
 * unallocatable), sized instead for a target with a bigger register file, such as
 * aarch64's 31 general registers and 32 vector ones. */
#define MIR_CLASS_SIZE 32u /* physical registers in each class */
#define MIR_FIRST_FLOAT MIR_CLASS_SIZE
#define MIR_PHYSICAL_COUNT (2 * MIR_CLASS_SIZE)
#define MIR_NO_REG 0xffffffffu
/* A register in a mask spanning both classes together, such as
 * MirInstruction's own implicit_uses/implicit_definitions and a target's
 * callee-saved set: wide enough for a float register's raw number, which
 * starts at MIR_FIRST_FLOAT, not at MIR_CLASS_SIZE/2. */
#define MIR_BIT(reg) (1ull << (reg))
/* Inclusive mask. Shift the last bit separately so register 63 is valid. */
#define MIR_RANGE(first, last) ((MIR_BIT(last) << 1) - MIR_BIT(first))
/* Special base "registers": their position is only known after allocation. */
#define MIR_FRAME 0xfffffffeu     /* the local variable area of the frame */
#define MIR_ARGUMENTS 0xfffffffdu /* arguments passed on the stack */

enum { MIR_INT, MIR_FLOAT }; /* register class */

enum { MIR_EMPTY, MIR_REG, MIR_IMMEDIATE, MIR_MEMORY, MIR_BLOCK, MIR_SYMBOL };

/* How to reach a symbol: the suffix added to its name in assembly. */
enum {
    MIR_DIRECT, MIR_PLT, MIR_GOT, MIR_TPOFF, MIR_GOTTPOFF, MIR_SECREL, MIR_GOTOFF, MIR_TLSGD, MIR_TLVP
};

typedef struct {
    uint8_t kind;
    uint8_t scale;      /* MEM */
    uint8_t relocation; /* MEM, SYM */
    uint8_t shift;      /* AArch64 REG: shift kind in the high two bits, count in the low six */
    uint32_t reg;       /* REG or memory base, MIR_NO_REG or MIR_FRAME */
    uint32_t index;     /* extra input register or MIR_NO_REG (memory index for MEM) */
    int64_t immediate;  /* IMM; MEM: displacement; BLOCK: block index */
    const char *symbol; /* MEM (code-relative address), SYM */
} MirOperand;

typedef struct {
    uint16_t opcode;
    uint8_t width;                                /* operation size in bytes: 1, 2, 4, 8 */
    uint8_t condition;                            /* condition of jumps, set and cmov */
    MirOperand operands[2];                       /* operands[0] is the destination */
    uint64_t implicit_uses, implicit_definitions; /* physical registers not named in operands */
    const char *text;                             /* ready text (asm) */
} MirInstruction;

static inline uint32_t mir_left_reg(const MirInstruction *instruction) {
    const MirOperand *dest = &instruction->operands[0];
    return dest->index != MIR_NO_REG ? dest->index : dest->reg;
}

typedef struct {
    VECTOR(MirInstruction) instructions;
    VECTOR(uint32_t) successors;
} MirBlock;

typedef struct {
    Arena arena;
    VECTOR(MirBlock) blocks; /* in code layout order */
    VECTOR(uint8_t) classes; /* class of virtual register r - MIR_PHYSICAL_COUNT */
    uint64_t frame_size;     /* bytes taken by variables in the frame */
    uint64_t written;        /* Physical registers written after allocation. */
    uint64_t variadic_save_size;
    bool has_inline_asm;
    bool needs_call_alignment; /* i386 also aligns frames that have calls but no locals. */
    uint16_t jump;
} MirFunction;

typedef struct {
    const char *text; /* assembly template */
    char roles[3];    /* for operands[0] and operands[1]: u reads, d writes, m modifies */
    bool is_copy;     /* register-to-register copy: a candidate for coalescing */
} MirOpcodeInfo;

typedef struct {
    const MirOpcodeInfo *opcode_table;
    uint32_t allocatable[2]; /* register masks per class */
    const uint8_t *order[2]; /* preferred order */
    uint16_t spill_load[2], spill_store[2]; /* One opcode per register class. */
    uint8_t spill_width;
} MirTarget;

static inline bool mir_is_reg(uint32_t reg) { return reg < MIR_ARGUMENTS; }

/* The extra input on a destination replaces its read in a two-address
 * instruction. On a source it supplies a third input, as in AArch64 MADD. */
static inline MirOperand mir_reg_pair(uint32_t reg, uint32_t input) {
    MirOperand operand = {.kind = MIR_REG, .reg = reg, .index = input};
    return operand;
}

static inline MirOperand mir_reg(uint32_t reg) { return mir_reg_pair(reg, MIR_NO_REG); }

static inline MirOperand mir_immediate(int64_t value) {
    MirOperand operand = {0};
    operand.kind = MIR_IMMEDIATE;
    operand.immediate = value;
    return operand;
}

static inline MirOperand mir_block(int64_t target) {
    MirOperand operand = {0};
    operand.kind = MIR_BLOCK;
    operand.immediate = target;
    return operand;
}

/* Negative targets refer to IR blocks until mir_link_blocks resolves them. */
static inline int64_t mir_pending_block(uint32_t index) { return -(int64_t)index - 1; }

static inline MirOperand mir_memory(uint32_t base, int64_t displacement) {
    MirOperand operand = {0};
    operand.kind = MIR_MEMORY;
    operand.reg = base;
    operand.index = MIR_NO_REG;
    operand.immediate = displacement;
    return operand;
}

static inline int mir_class(const MirFunction *function, uint32_t reg) {
    if (reg < MIR_PHYSICAL_COUNT) return reg >= MIR_FIRST_FLOAT ? MIR_FLOAT : MIR_INT;
    return function->classes.data[reg - MIR_PHYSICAL_COUNT];
}

uint32_t mir_new_reg(MirFunction *function, int reg_class);
/* A wide local keeps consecutive virtual IDs even when its limbs get
 * unrelated physical registers or stack slots during allocation. */
static inline uint32_t mir_new_regs(MirFunction *function, int reg_class, uint32_t count) {
    uint32_t first = mir_new_reg(function, reg_class);
    for (uint32_t index = 1; index < count; index++) mir_new_reg(function, reg_class);
    return first;
}

int64_t mir_slot(MirFunction *function, uint64_t size, uint64_t align); /* offset from MIR_FRAME */
uint32_t mir_new_block(MirFunction *function);
MirInstruction *mir_emit(MirFunction *function, uint32_t block_index, int opcode, int width,
                         MirOperand destination, MirOperand source);
void mir_link_blocks(MirFunction *function, const uint32_t *block_starts, int jump, int branch);
int mir_saved_registers(uint8_t *saved, uint64_t mask);

#endif
