#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "asm_text.h"

static void skip_space(AsmText *statement) {
    while (statement->next < statement->end &&
           (*statement->next == ' ' || *statement->next == '\t' || *statement->next == '\r'))
        statement->next++;
}

bool asm_text_next(const char **text, bool riscv_comments, AsmText *statement) {
    while (**text) {
        const char *start = *text, *end = start;
        bool comment = false;
        while (*end && *end != '\n' && *end != ';') {
            comment = riscv_comments ? *end == '#' : *end == '/' && end[1] == '/';
            if (comment) break;
            end++;
        }
        statement->next = start;
        statement->end = end;
        if (comment) while (*end && *end != '\n') end++;
        *text = *end ? end + 1 : end;
        if (!asm_text_done(statement)) return true;
    }
    return false;
}

bool asm_text_word(AsmText *statement, char *word, size_t capacity) {
    const char *start, *end;
    size_t size;
    skip_space(statement);
    start = end = statement->next;
    while (end < statement->end &&
           ((*end >= '0' && *end <= '9') || (*end >= 'a' && *end <= 'z') ||
            (*end >= 'A' && *end <= 'Z') || *end == '_' || *end == '.' ||
            (end == start && (*end == '-' || *end == '+'))))
        end++;
    size = (size_t)(end - start);
    if (!size || size >= capacity) return false;
    memcpy(word, start, size);
    word[size] = '\0';
    statement->next = end;
    return true;
}

bool asm_text_eat(AsmText *statement, char punctuation) {
    skip_space(statement);
    if (statement->next == statement->end || *statement->next != punctuation) return false;
    statement->next++;
    return true;
}

bool asm_text_number(AsmText *statement, int64_t *value) {
    char word[32], *end;
    if (!asm_text_word(statement, word, sizeof word)) return false;
    errno = 0;
    *value = strtoll(word, &end, 0);
    return *end == '\0' && errno != ERANGE;
}

bool asm_text_done(AsmText *statement) {
    skip_space(statement);
    return statement->next == statement->end;
}
