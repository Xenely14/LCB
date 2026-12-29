/* x86-32 instruction selection: shared by the parts translating IR to machine code. */
#ifndef X86_32_LOWER_H
#define X86_32_LOWER_H

#include "codegen/lower.h"
#include "x86_32.h"

/* ---------------- instructions and registers ---------------- */

MirInstruction *x86_32_emit(Lowering *lowering, int opcode, MirOperand destination,
                           MirOperand source);
MirInstruction *x86_32_emit0(Lowering *lowering, int opcode);

uint32_t x86_32_new_reg(Lowering *lowering);
uint32_t x86_32_flag_value(Lowering *lowering, int condition);
void x86_32_copy(Lowering *lowering, uint32_t destination, uint32_t source);

static inline void x86_32_set_result(Lowering *lowering, const IrInstruction *instruction, uint32_t value) {
    if (instruction->result) x86_32_copy(lowering, lowering->local_registers[instruction->result], value);
}

uint32_t x86_32_bits(Lowering *lowering, IrType type); /* up to 32 */

uint32_t x86_32_value(Lowering *lowering, IrOperand operand, IrType type);
uint32_t x86_32_number(Lowering *lowering, uint32_t value);
uint32_t x86_32_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed);
uint32_t x86_32_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed);
static inline uint32_t x86_32_binary(Lowering *lowering, int opcode, uint32_t left, MirOperand right) {
    return lower_two_address(lowering, opcode, 4, left, right);
}

uint32_t x86_32_double_shift(Lowering *lowering, bool left, uint32_t word, uint32_t adjacent,
                             MirOperand count);

/* The one-operand multiply and divide instructions write edx:eax. */
void x86_32_one_operand_math(Lowering *lowering, int opcode, uint32_t operand, uint32_t uses);
void x86_32_bit_operation(Lowering *lowering, const IrInstruction *instruction);
void x86_32_atomic(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- memory ---------------- */

MirOperand x86_32_address(Lowering *lowering, IrOperand pointer);
MirOperand x86_32_at(MirOperand memory, int64_t offset);
uint32_t x86_32_lea(Lowering *lowering, MirOperand memory);
MirOperand x86_32_local_address(Lowering *lowering, const char *name);
MirOperand x86_32_symbol_target(Lowering *lowering, const IrSymbol *symbol);
MirOperand x86_32_external_target(Lowering *lowering, const char *name);
void x86_32_stack_adjust(Lowering *lowering, int64_t bytes); /* esp -= bytes */
void x86_32_copy_memory(Lowering *lowering, MirOperand destination, MirOperand source, uint64_t size);

/* ---------------- calls (x86_32_call.c) ---------------- */

void x86_32_entry(Lowering *lowering);
void x86_32_call(Lowering *lowering, const IrInstruction *instruction);
void x86_32_call_words(Lowering *lowering, const char *name, const uint32_t *arguments, uint32_t count);
void x86_32_return(Lowering *lowering, const IrInstruction *instruction);
void x86_32_vastart(Lowering *lowering, const IrInstruction *instruction);
void x86_32_vaarg(Lowering *lowering, const IrInstruction *instruction);
void x86_32_asm(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- wide integers: 33..128 bits (x86_32_wide.c) ---------------- */

/* Only the words occupied by the declared width name live registers. */
typedef struct {
    uint32_t word[4];
} WordRegs;

static inline uint32_t x86_32_word_count(uint32_t bits) { return (bits + 31) / 32; }

static inline WordRegs x86_32_wide_regs(uint32_t first, uint32_t count) {
    WordRegs result = {0};
    for (uint32_t index = 0; index < count; index++) result.word[index] = first + index;
    return result;
}

WordRegs x86_32_wide_value(Lowering *lowering, IrOperand operand, uint32_t bits);
void x86_32_wide_copy(Lowering *lowering, uint32_t destination, WordRegs source, uint32_t count);
void x86_32_set_wide(Lowering *lowering, IrOperand local, WordRegs value);
WordRegs x86_32_load_words(Lowering *lowering, MirOperand source, uint32_t count);
void x86_32_store_words(Lowering *lowering, MirOperand destination, WordRegs value,
                        uint32_t bits, uint32_t count);
void x86_32_set_pair(Lowering *lowering, IrOperand local, uint32_t low, uint32_t high);
void x86_32_wide_binary(Lowering *lowering, const IrInstruction *instruction, int opcode, uint32_t bits);
int x86_32_case_condition(Lowering *lowering, WordRegs value, const IrCase *entry, uint32_t bits);
void x86_32_wide_division(Lowering *lowering, const IrInstruction *instruction, uint32_t bits, Division outputs);
bool x86_32_lower_wide(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- floating point: f32/f64 only (x86_32_float.c) ---------------- */

uint32_t x86_32_float_bits(IrType type); /* 0 if not float, else 32 or 64 */
MirOperand x86_32_float_address(Lowering *lowering, IrOperand operand, IrType type);
void x86_32_float_copy(Lowering *lowering, MirOperand destination, MirOperand source, uint32_t bits);
bool x86_32_lower_float(Lowering *lowering, const IrInstruction *instruction);

#endif
