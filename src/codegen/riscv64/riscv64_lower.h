#ifndef RISCV64_LOWER_H
#define RISCV64_LOWER_H

#include "riscv64.h"
#include "codegen/wide.h"

uint32_t riscv64_test_word(Lowering *lowering, uint32_t value, bool zero);
uint32_t riscv64_invert_bool(Lowering *lowering, uint32_t value);
void riscv64_copy(Lowering *lowering, uint32_t destination,
                  uint32_t source); /* by the class of the destination */

int riscv64_width(Lowering *lowering, IrType type);     /* 4 or 8: the width to compute in */
uint32_t riscv64_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits);

uint32_t riscv64_value(Lowering *lowering, IrOperand operand, IrType type);
uint32_t riscv64_number(Lowering *lowering, uint64_t value); /* an arbitrary 64-bit constant */
uint32_t riscv64_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed);

extern const LowerOps riscv64_ops;

/* ---------------- memory ---------------- */

uint32_t riscv64_address(Lowering *lowering, IrOperand pointer); /* register holding the address */
uint32_t riscv64_load(Lowering *lowering, uint32_t address, uint64_t size, int reg_class);
void riscv64_store(Lowering *lowering, uint32_t address, uint32_t value, uint64_t size);
MirOperand riscv64_symbol_target(const IrSymbol *symbol); /* call operand, no GOT: see riscv64_call.c */
uint32_t riscv64_symbol_address(Lowering *lowering, const IrSymbol *symbol);

/* ---------------- jumps ---------------- */

/* operands[0] is the tested register; condition is RISCV_BEQZ or RISCV_BNEZ. */
void riscv64_branch(Lowering *lowering, uint32_t tested, int condition, int64_t if_true,
                    int64_t otherwise);

/* ---------------- calls (riscv64_call.c) ---------------- */

void riscv64_entry(Lowering *lowering);
void riscv64_call(Lowering *lowering, const IrInstruction *instruction);
void riscv64_call_runtime(Lowering *lowering, const char *name, const uint32_t *arguments, uint32_t count);
void riscv64_return(Lowering *lowering, const IrInstruction *instruction);
void riscv64_vastart(Lowering *lowering, const IrInstruction *instruction);
void riscv64_vaarg(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- inline asm (riscv64_asm.c) ---------------- */

void riscv64_asm(Lowering *lowering, const IrInstruction *instruction);

#endif
