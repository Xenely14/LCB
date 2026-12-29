/* Construct IR directly from a frontend. Verify the module before optimizing
 * or compiling. Verification infers local types and checks the operands.
 * Handles are indices. Names are copied to the module arena, and ir_print
 * disambiguates local and block names when needed. */
#ifndef BUILD_H
#define BUILD_H
#include "ir/ir.h"

/* ---------------- symbols ---------------- */

/* Look up a symbol, creating a placeholder for a forward reference. */
uint32_t ir_build_find_symbol(IrModule *module, const char *name, size_t length, uint32_t line);

/* Declare a function or data symbol. A duplicate declaration returns a
 * diagnostic. If non-NULL, out_index receives the symbol index either way. */
const char *ir_build_declare(IrModule *module, const char *name, size_t length, int kind,
                             uint8_t flags, uint32_t line, uint32_t *out_index);

/* ---------------- functions: parameters, locals, blocks ---------------- */

/* Attach a fresh body to a function symbol. Local index zero is reserved. */
IrFunction *ir_build_function(IrModule *module, uint32_t symbol);

/* Create a new local even when the name repeats. NULL generates a name. */
IrOperand ir_build_local(IrModule *module, IrFunction *function, const char *name);

/* A NULL name denotes an unnamed extern parameter and returns IR_NONE. */
IrOperand ir_build_parameter(IrModule *module, IrFunction *function, IrType type, uint8_t extension,
                             bool valist, const char *name);

/* Creation order is layout order. Create the entry block first. A NULL
 * name generates a label. Reserve blocks before emitting jumps to them. */
uint32_t ir_build_block(IrModule *module, IrFunction *function, const char *name);

/* ---------------- instructions ---------------- */

/* Return the instruction's result. Pass an existing local to assign it.
 * IR_NONE creates a local for required results and discards optional ones
 * (calls, inline assembly and atomic read-modify-write operations).
 * Use the call, switch, phi and asm helpers to populate side tables. */
IrOperand ir_build_instruction(IrModule *module, IrFunction *function, uint32_t block,
                               IrInstruction instruction);

/* Arithmetic and comparisons take the operand type. Comparisons produce i1. */
IrOperand ir_build_binary(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                          IrType type, IrOperand first, IrOperand second, IrOperand result,
                          uint32_t line);

/* Any "Ta" opcode: fneg, ctz, clz, popcount, bswap, copy. */
IrOperand ir_build_unary(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                         IrType type, IrOperand first, IrOperand result, uint32_t line);

/* Any cast: zext, sext, trunc, fpext, fptrunc, fptosi, fptoui, sitofp,
 * uitofp, ptrtoint, inttoptr, bitcast. `from`/`to` match "T ... to T2". */
IrOperand ir_build_cast(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                        IrType from, IrType to, IrOperand first, IrOperand result, uint32_t line);

IrOperand ir_build_select(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                          IrOperand condition, IrOperand if_true, IrOperand if_false,
                          IrOperand result, uint32_t line);

/* `count` is the (isize) element count, or IR_NONE for a plain, unsized
 * alloca of exactly one `type` (matching alloca T with no "[, N]"). `align`
 * 0 means natural alignment. */
IrOperand ir_build_alloca(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                          IrOperand count, uint32_t align, IrOperand result, uint32_t line);

IrOperand ir_build_load(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                        IrOperand pointer, bool is_volatile, uint32_t align, IrOperand result,
                        uint32_t line);

void ir_build_store(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                    IrOperand value, IrOperand pointer, bool is_volatile, uint32_t align,
                    uint32_t line);

/* memcpy/memmove/memset: opcode is IR_OP_MEMCPY/MEMMOVE/MEMSET; `second` is
 * the source pointer (memcpy/memmove) or the i8 fill value (memset);
 * `third` is the (isize) byte count. No result. */
void ir_build_mem(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                  IrOperand first, IrOperand second, IrOperand third, uint32_t line);

/* `aggregate_type` is the struct/union type `pointer` points into. */
IrOperand ir_build_fieldptr(IrModule *module, IrFunction *function, uint32_t block,
                            IrType aggregate_type, IrOperand pointer, uint32_t field,
                            IrOperand result, uint32_t line);

/* `element_type` is what `pointer` is an array of; `index` is an isize
 * element count, not a byte offset (ptradd below is the byte-offset one). */
IrOperand ir_build_elemptr(IrModule *module, IrFunction *function, uint32_t block,
                           IrType element_type, IrOperand pointer, IrOperand index,
                           IrOperand result, uint32_t line);

IrOperand ir_build_ptradd(IrModule *module, IrFunction *function, uint32_t block, IrOperand pointer,
                          IrOperand byte_offset, IrOperand result, uint32_t line);

/* `symbol` constant operand (see ir_const_symbol) naming an IR_SYMBOL_TLS
 * data symbol. */
IrOperand ir_build_tlsaddr(IrModule *module, IrFunction *function, uint32_t block, IrOperand symbol,
                           IrOperand result, uint32_t line);

IrOperand ir_build_atomic_load(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                               IrOperand pointer, uint8_t order, IrOperand result, uint32_t line);

void ir_build_atomic_store(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                           IrOperand value, IrOperand pointer, uint8_t order, uint32_t line);

/* opcode is one of IR_OP_ATOMIC_ADD/SUB/AND/OR/XOR/XCHG. Pass a local to
 * receive the previous value or IR_NONE to discard it. */
IrOperand ir_build_atomic_rmw(IrModule *module, IrFunction *function, uint32_t block, int opcode,
                              IrType type, IrOperand pointer, IrOperand value, uint8_t order,
                              IrOperand result, uint32_t line);

/* result == IR_NONE discards the old value read back (cmpxchg may ignore
 * its result too). */
IrOperand ir_build_cmpxchg(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                           IrOperand pointer, IrOperand expected, IrOperand desired, uint8_t order,
                           IrOperand result, uint32_t line);

void ir_build_fence(IrModule *module, IrFunction *function, uint32_t block, uint8_t order,
                    uint32_t line);

void ir_build_vastart(IrModule *module, IrFunction *function, uint32_t block, IrOperand valist,
                      uint32_t line);

IrOperand ir_build_vaarg(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                         IrOperand valist, IrOperand result, uint32_t line);

/* ---- terminators ---- */

void ir_build_jmp(IrModule *module, IrFunction *function, uint32_t block, uint32_t target,
                  uint32_t line);

void ir_build_br(IrModule *module, IrFunction *function, uint32_t block, IrOperand condition,
                 uint32_t if_true, uint32_t if_false, uint32_t line);

/* value IR_NONE means a bare "ret" with no value. */
void ir_build_ret(IrModule *module, IrFunction *function, uint32_t block, IrOperand value,
                  uint32_t line);

void ir_build_trap(IrModule *module, IrFunction *function, uint32_t block, uint32_t line);
void ir_build_unreachable(IrModule *module, IrFunction *function, uint32_t block, uint32_t line);

/* ---- the opcodes with a side-table ---- */

/* fixed_count equals argument_count for ordinary calls. For variadic calls
 * pass the number of fixed arguments, or IR_VARIADIC_EMPTY if there are no
 * extra arguments. IR_NONE omits the environment or discards the result. */
#define IR_VARIADIC_EMPTY UINT32_MAX
IrOperand ir_build_call(IrModule *module, IrFunction *function, uint32_t block, uint8_t convention,
                        IrType type, uint8_t extension, IrOperand environment, IrOperand callee,
                        const IrArgument *arguments, uint32_t argument_count, uint32_t fixed_count,
                        IrOperand result, uint32_t line);

/* `cases`/`case_count` describe every value (or, for a case with
 * low != high, range) and its target block. */
void ir_build_switch(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                     IrOperand value, uint32_t default_block, const IrCase *cases,
                     uint32_t case_count, uint32_t line);

IrOperand ir_build_phi(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                       const IrIncoming *incoming, uint32_t incoming_count, IrOperand result,
                       uint32_t line);

/* The input and clobber vectors must live in the module arena. */
IrOperand ir_build_asm(IrModule *module, IrFunction *function, uint32_t block, IrType type,
                      IrAsm inline_asm, IrOperand result, uint32_t line);

/* ---------------- constants ---------------- */

/* An arbitrary-width integer constant; `negative` matches how the text
 * format records a literal written with a leading '-' (int128_negate is not
 * applied for you). For the common case of a value that fits an int64_t,
 * ir_const_i64 is simpler. */
IrOperand ir_const_int(IrModule *module, Int128 value, bool negative);
IrOperand ir_const_i64(IrModule *module, int64_t value);
IrOperand ir_const_bool(IrModule *module, bool value);
IrOperand ir_const_float(IrModule *module, double value);

/* The address of symbol `symbol` (an index from ir_build_declare or
 * ir_build_find_symbol) as a constant operand -- e.g. a call's callee, or a
 * data initializer's "$name + N". */
IrOperand ir_const_symbol(IrModule *module, uint32_t symbol);

/* A NUL-terminated C string literal: `text` is copied into module->arena,
 * so the caller's own buffer need not outlive this call. */
IrOperand ir_const_cstring(IrModule *module, const char *text, uint32_t length);

#endif
