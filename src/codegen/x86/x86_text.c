/* Small Intel-syntax subset for frame-free functions in native objects.
 * The assembly output path passes the full source to the target assembler. */
#include <string.h>

#include "encode.h"
#include "codegen/asm_text.h"
#include "codegen/x86_64/x86.h"

static int parse_reg(AsmText *s, bool mode32, int *width) {
    char name[8];
    if (!asm_text_word(s, name, sizeof name)) return -1;
    int reg = x86_register(name);
    if (reg < 0 || reg >= (mode32 ? 8 : 16)) return -1;
    int size = !strcmp(name, x86_register_name(reg, 4)) ? 4 : 8;
    if ((*width && *width != size) || (mode32 && size != 4) ||
        strcmp(name, x86_register_name(reg, size))) return -1;
    *width = size;
    return reg;
}

static void rex(Buffer *out, int width, int reg, int base) {
    unsigned byte = 0x40 | (width == 8 ? 8 : 0) | (reg >= 8 ? 4 : 0) | (base >= 8);
    if (byte != 0x40) buffer_u8(out, (uint8_t)byte);
}

static bool encode(Buffer *out, AsmText *s, bool mode32) {
    static const char *const ops[] = {"add", "or", "adc", "sbb", "and", "sub", "xor", "cmp"};
    char op[8];
    int64_t n;
    if (!asm_text_word(s, op, sizeof op)) return false;
    if (!strcmp(op, "nop")) { buffer_u8(out, 0x90); return true; }
    if (!strcmp(op, "ret")) {
        if (asm_text_done(s)) buffer_u8(out, 0xc3);
        else {
            if (!asm_text_number(s, &n) || n < 0 || n > UINT16_MAX) return false;
            buffer_u8(out, 0xc2);
            buffer_u16(out, (uint16_t)n);
        }
        return true;
    }

    int width = 0, reg = parse_reg(s, mode32, &width);
    if (reg < 0) return false;
    if (!strcmp(op, "push") || !strcmp(op, "pop")) {
        if (width != (mode32 ? 4 : 8)) return false;
        rex(out, 4, 0, reg);
        buffer_u8(out, (uint8_t)((op[1] == 'u' ? 0x50 : 0x58) + (reg & 7)));
        return true;
    }
    if (!asm_text_eat(s, ',')) return false;
    int group = 0;
    while (group < 8 && strcmp(op, ops[group])) group++;
    bool mov = !strcmp(op, "mov"), lea = !strcmp(op, "lea"), mul = !strcmp(op, "imul");
    if (group == 8 && !mov && !lea && !mul) return false;
    AsmText number = *s;
    if (asm_text_number(&number, &n)) {
        if (lea || mul || (width == 4 && (n < INT32_MIN || n > UINT32_MAX))) return false;
        *s = number;
        rex(out, width, 0, reg);
        if (mov) {
            buffer_u8(out, (uint8_t)(0xb8 + (reg & 7)));
            buffer_word(out, (uint64_t)n, (unsigned)width);
        } else {
            if (width == 8 && (n < INT32_MIN || n > INT32_MAX)) return false;
            buffer_u8(out, fits_i8(n) ? 0x83 : 0x81);
            buffer_u8(out, (uint8_t)(0xc0 | (group << 3) | (reg & 7)));
            buffer_word(out, (uint64_t)n, fits_i8(n) ? 1 : 4);
        }
        return true;
    }
    MirOperand src;
    if (asm_text_eat(s, '[')) {
        int size = mode32 ? 4 : 8, base = parse_reg(s, mode32, &size);
        if (base < 0) return false;
        n = 0;
        bool neg = asm_text_eat(s, '-');
        if (neg || asm_text_eat(s, '+')) {
            if (!asm_text_number(s, &n) || n < 0 || n > (int64_t)INT32_MAX + neg) return false;
            if (neg) n = -n;
        }
        if (!asm_text_eat(s, ']')) return false;
        src = mir_memory((uint32_t)base, n);
    } else {
        int rhs = parse_reg(s, mode32, &width);
        if (rhs < 0 || lea) return false;
        src = mir_reg((uint32_t)rhs);
    }
    rex(out, width, reg, (int)src.reg);
    if (mul) buffer_u8(out, 0x0f);
    buffer_u8(out, (uint8_t)(mov ? 0x8b : lea ? 0x8d : mul ? 0xaf : 3 + group * 8));
    x86_modrm(out, (uint32_t)reg, &src);
    return true;
}

bool x86_naked(Buffer *output, const char *text, bool mode32) {
    AsmText s;
    while (asm_text_next(&text, true, &s))
        if (!encode(output, &s, mode32) || !asm_text_done(&s)) return false;
    return true;
}
