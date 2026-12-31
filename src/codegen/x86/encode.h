/* Shared object encoding for i386 and x86-64. */
#ifndef X86_ENCODE_H
#define X86_ENCODE_H

#include "common.h"
#include "object/bytes.h"
#include "object/object.h"

static inline bool fits_i8(int64_t value) { return value >= -128 && value <= 127; }

/* Write ModR/M, optional SIB and displacement. For a symbol, stop before
 * the displacement and let the caller supply the target-specific relocation. */
static inline bool x86_modrm(Buffer *output, uint32_t field, const MirOperand *operand) {
    uint8_t reg = (uint8_t)((field & 7) << 3);
    if (operand->kind == MIR_REG) {
        buffer_u8(output, (uint8_t)(0xc0 | reg | (operand->reg & 7)));
        return false;
    }
    uint32_t base = operand->kind == MIR_MEMORY ? operand->reg : MIR_NO_REG;
    uint32_t index = operand->kind == MIR_MEMORY ? operand->index : MIR_NO_REG;
    uint32_t base_bits = base == MIR_NO_REG ? 5 : base & 7;
    bool sib = index != MIR_NO_REG || base_bits == 4;
    uint8_t mode = 0;
    if (base != MIR_NO_REG) {
        if (operand->symbol || !fits_i8(operand->immediate)) mode = 0x80;
        else if (operand->immediate || base_bits == 5) mode = 0x40; /* bp/r13 needs at least disp8 */
    }
    buffer_u8(output, (uint8_t)(mode | reg | (sib ? 4 : base_bits)));
    if (sib) {
        uint32_t scale = operand->scale == 8 ? 3 : operand->scale == 4 ? 2 : operand->scale == 2 ? 1 : 0;
        uint32_t index_bits = index == MIR_NO_REG ? 4 : index & 7;
        buffer_u8(output, (uint8_t)((scale << 6) | (index_bits << 3) | base_bits));
    }
    if (operand->symbol) return true;
    if (base == MIR_NO_REG || mode == 0x80) buffer_u32(output, (uint32_t)operand->immediate);
    else if (mode == 0x40) buffer_u8(output, (uint8_t)operand->immediate);
    return false;
}

/* Encodes one function's machine code and symbol into object. A false result
 * aborts the object build. The text path handles raw inline assembly. */
bool x86_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol,
                         uint32_t index);
bool x86_32_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol);
void x86_32_write_got_thunk(Object *object, const char *name);
bool x86_naked(Buffer *output, const char *text, bool mode32);

#endif
