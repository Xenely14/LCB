#ifndef X86_LOWER_H
#define X86_LOWER_H

#include "x86.h"
#include "codegen/wide.h"

void x86_emit_call(Lowering *lowering, MirOperand target, uint64_t uses, const X86Abi *abi);
uint32_t x86_flag_value(Lowering *lowering, int condition);
void x86_copy(Lowering *lowering, uint32_t destination,
              uint32_t source); /* by the class of the destination */

uint32_t x86_bits(Lowering *lowering, IrType type); /* up to 64 */
uint32_t x86_bit_operation_value(Lowering *lowering, int opcode, uint32_t value, uint32_t bits);
int x86_width(Lowering *lowering, IrType type);     /* 4 or 8: the width to compute in */

/* mul1/imul1/div/idiv: rdx:rax on input and output. */
void x86_one_operand_math(Lowering *lowering, int opcode, int width, uint32_t operand,
                          uint32_t uses);

extern const LowerOps x86_ops;
uint32_t x86_value(Lowering *lowering, IrOperand operand, IrType type);
uint32_t x86_number(Lowering *lowering, uint64_t value, int width);
/* A value sign- or zero-extended to width bytes. */
uint32_t x86_extended(Lowering *lowering, IrOperand operand, IrType type, bool is_signed,
                      int width);
uint32_t x86_extend_reg(Lowering *lowering, uint32_t source, uint32_t bits, bool is_signed,
                        int width);

/* ---------------- memory ---------------- */

void x86_save_address(Lowering *lowering, IrOperand local, MirOperand address);
MirOperand x86_address(Lowering *lowering, IrOperand pointer);
MirOperand x86_at(MirOperand memory, uint64_t offset);
uint32_t x86_lea(Lowering *lowering, MirOperand memory);
uint32_t x86_load_bytes(Lowering *lowering, MirOperand memory,
                        uint64_t size); /* 1..8 bytes, zero-padded */
void x86_store_bytes(Lowering *lowering, MirOperand memory, uint32_t reg, uint64_t size);
void x86_copy_memory(Lowering *lowering, MirOperand destination, MirOperand source, uint64_t size);
void x86_copy_block(Lowering *lowering, MirOperand destination, MirOperand source,
                    uint64_t size); /* large ones use memcpy */
MirOperand x86_symbol_target(Lowering *lowering, const IrSymbol *symbol,
                             bool through_got);             /* call operand */
void x86_stack_allocate(Lowering *lowering, uint32_t size); /* rsp -= size, a multiple of 16 */

/* ---------------- jumps ---------------- */

/* ---------------- calls (x86_call.c) ---------------- */

void x86_entry(Lowering *lowering);
void x86_call(Lowering *lowering, const IrInstruction *instruction);
void x86_call_libc(Lowering *lowering, const char *name, const uint32_t arguments[3]);
void x86_return(Lowering *lowering, const IrInstruction *instruction);
void x86_vastart(Lowering *lowering, const IrInstruction *instruction);
void x86_vaarg(Lowering *lowering, const IrInstruction *instruction);

/* ---------------- inline asm (x86_asm.c) ---------------- */

void x86_asm(Lowering *lowering, const IrInstruction *instruction);

#endif
