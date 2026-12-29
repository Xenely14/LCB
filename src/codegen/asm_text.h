/* A statement in an expanded inline assembly template. */
#ifndef ASM_TEXT_H
#define ASM_TEXT_H

#include "ir/ir.h"

typedef struct {
    const char *next, *end;
} AsmText;

bool asm_text_next(const char **text, bool riscv_comments, AsmText *statement);
bool asm_text_word(AsmText *statement, char *word, size_t capacity);
bool asm_text_eat(AsmText *statement, char punctuation);
bool asm_text_number(AsmText *statement, int64_t *value);
bool asm_text_done(AsmText *statement);

#endif
