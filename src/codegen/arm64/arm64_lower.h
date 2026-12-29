#ifndef ARM64_LOWER_H
#define ARM64_LOWER_H

#include "arm64.h"
#include "codegen/wide.h"

uint32_t arm64_flag_value(Lowering *lowering, int condition);
void arm64_copy(Lowering *lowering, uint32_t destination,
                uint32_t source); /* by the class of the destination */

int arm64_width(Lowering *lowering, IrType type);     /* 4 or 8: the width to compute in */
uint32_t arm64_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits);

uint32_t arm64_value(Lowering *lowering, IrOperand operand, IrType type);
uint32_t arm64_number(Lowering *lowering, uint64_t value); /* loads an arbitrary 64-bit constant */
/* A value sign- or zero-extended to width bytes (4 or 8). */
uint32_t arm64_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed,
                        int width);
uint32_t arm64_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed,
                          int width);

extern const LowerOps arm64_ops;
extern const uint8_t arm64_conditions[];

/* ---------------- memory ---------------- */

uint32_t arm64_address(Lowering *lowering, IrOperand pointer); /* register holding the address */
uint32_t arm64_load(Lowering *lowering, uint32_t address, uint64_t size, int reg_class);
void arm64_store(Lowering *lowering, uint32_t address, uint32_t value, uint64_t size);
MirOperand arm64_symbol_target(Lowering *lowering, const char *name);
uint32_t arm64_symbol_address(Lowering *lowering, const IrSymbol *symbol);

/* ---------------- calls (arm64_call.c) ---------------- */

void arm64_entry(Lowering *lowering);
void arm64_call(Lowering *lowering, const IrInstruction *instruction);
void arm64_call_libc(Lowering *lowering, const char *name, const uint32_t arguments[3]);
void arm64_emit_call(Lowering *lowering, MirOperand target, uint64_t uses);
void arm64_probe_stack(Lowering *lowering, uint32_t target);
void arm64_return(Lowering *lowering, const IrInstruction *instruction);
void arm64_vastart(Lowering *lowering, const IrInstruction *instruction);
void arm64_vaarg(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- inline asm (arm64_asm.c) ---------------- */

void arm64_asm(Lowering *lowering, const IrInstruction *instruction);

#endif
