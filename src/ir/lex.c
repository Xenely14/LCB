#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lex.h"

/* Own character classes: they do not depend on the locale. */
static bool is_digit(int character) { return character >= '0' && character <= '9'; }
static bool is_alpha(int character) {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           character == '_';
}
static bool is_name(int character) {
    return is_alpha(character) || is_digit(character) || character == '.';
}

static int hex_value(int character) {
    if (is_digit(character)) return character - '0';
    if (character >= 'a' && character <= 'f') return character - 'a' + 10;
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    return -1;
}

static int peek(const Lexer *lexer, size_t offset) {
    return (size_t)(lexer->end - lexer->position) > offset ? (unsigned char)lexer->position[offset]
                                                           : 0;
}

static void fail(Lexer *lexer, Token *token, const char *message) {
    if (!lexer->failed) {
        lexer->error->line = token->line;
        lexer->error->column = token->column;
        snprintf(lexer->error->message, sizeof lexer->error->message, "%s", message);
        lexer->failed = true;
    }
    token->kind = TOKEN_EOF;
}

void lexer_init(Lexer *lexer, const char *source, size_t length, IrError *error) {
    memset(lexer, 0, sizeof *lexer);
    lexer->position = source;
    lexer->end = source + length;
    if (length >= 3 && memcmp(source, "\xEF\xBB\xBF", 3) == 0) lexer->position += 3; /* BOM */
    lexer->line_start = lexer->position;
    lexer->line = 1;
    lexer->previous = TOKEN_NEWLINE;
    lexer->error = error;
}

static void set_text(Lexer *lexer, Token *token, const char *text, size_t length) {
    lexer->buffer.length = 0;
    buffer_put(&lexer->buffer, text, length);
    token->text = lexer->buffer.data;
    token->length = (uint32_t)length;
}

/* A quoted string; lexer->position points at the opening quote. */
static void lex_string(Lexer *lexer, Token *token, int kind) {
    lexer->position++;
    lexer->buffer.length = 0;
    for (;;) {
        const char *part = lexer->position;
        while (lexer->position < lexer->end && *lexer->position != '"' &&
               *lexer->position != '\\' && *lexer->position != '\n')
            lexer->position++;
        if (lexer->position == lexer->end || *lexer->position == '\n') break;
        buffer_put(&lexer->buffer, part, (size_t)(lexer->position - part));
        if (*lexer->position++ == '"') {
            token->kind = kind;
            token->text = lexer->buffer.data;
            token->length = (uint32_t)lexer->buffer.length;
            return;
        }
        if (lexer->position == lexer->end) break;
        int character = (unsigned char)*lexer->position++;
        switch (character) {
        case 'n': character = '\n'; break;
        case 't': character = '\t'; break;
        case 'r': character = '\r'; break;
        case '0': character = 0; break;
        case '\\': case '"': break;
        case 'x': {
            int high = hex_value(peek(lexer, 0)), low = hex_value(peek(lexer, 1));
            if (high < 0 || low < 0) goto bad_escape;
            character = high * 16 + low;
            lexer->position += 2;
            break;
        }
        default: goto bad_escape;
        }
        *buffer_extend(&lexer->buffer, 1) = (char)character;
    }
    fail(lexer, token, "unterminated string");
    return;
bad_escape:
    fail(lexer, token, "unknown escape in string");
}

/* strtod depends on the locale, while the IR always uses a dot. */
static double parse_double(Lexer *lexer, const char *text, size_t length) {
    char *dot;
    lexer->buffer.length = 0;
    buffer_put(&lexer->buffer, text, length);
    dot = strchr(lexer->buffer.data, '.');
    if (dot) *dot = localeconv()->decimal_point[0];
    return strtod(lexer->buffer.data, NULL);
}

/* Accumulate one digit and return the carry into the next 64-bit word. */
static uint32_t append_digit(uint64_t *word, uint32_t base, uint32_t digit) {
    uint64_t low = (uint64_t)(uint32_t)*word * base + digit;
    uint64_t high = (*word >> 32) * base + (low >> 32);
    *word = high << 32 | (uint32_t)low;
    return (uint32_t)(high >> 32);
}

static void lex_number(Lexer *lexer, Token *token) {
    const char *start = lexer->position;
    uint32_t base = 10;
    bool is_float = false;
    bool overflow = false;
    Int128 value = {0, 0};

    if (*lexer->position == '-') {
        token->negative = true;
        lexer->position++;
        if (lexer->end - lexer->position >= 3 &&
            (memcmp(lexer->position, "inf", 3) == 0 || memcmp(lexer->position, "nan", 3) == 0) &&
            !is_name(peek(lexer, 3))) {
            token->kind = TOKEN_FLOAT;
            token->float_value = lexer->position[0] == 'i' ? -HUGE_VAL : (double)NAN;
            lexer->position += 3;
            return;
        }
        if (!is_digit(peek(lexer, 0))) {
            fail(lexer, token, "expected a number after '-'");
            return;
        }
    }
    if (peek(lexer, 0) == '0' && (peek(lexer, 1) == 'x' || peek(lexer, 1) == 'X'))
        base = 16;
    else if (peek(lexer, 0) == '0' && (peek(lexer, 1) == 'b' || peek(lexer, 1) == 'B'))
        base = 2;
    if (base != 10) lexer->position += 2;
    const char *digits = lexer->position;
    while (lexer->position < lexer->end) {
        int digit = hex_value((unsigned char)*lexer->position);
        if (digit < 0 || (uint32_t)digit >= base) break;
        uint32_t carry = append_digit(&value.low, base, (uint32_t)digit);
        if ((carry || value.high) && append_digit(&value.high, base, carry)) overflow = true;
        lexer->position++;
    }
    if (lexer->position == digits) {
        fail(lexer, token, "number has no digits");
        return;
    }

    if (base == 10) {
        if (peek(lexer, 0) == '.' && is_digit(peek(lexer, 1))) {
            is_float = true;
            lexer->position++;
            while (is_digit(peek(lexer, 0))) lexer->position++;
        }
        if ((peek(lexer, 0) == 'e' || peek(lexer, 0) == 'E') &&
            (is_digit(peek(lexer, 1)) ||
             ((peek(lexer, 1) == '+' || peek(lexer, 1) == '-') && is_digit(peek(lexer, 2))))) {
            is_float = true;
            lexer->position += 2;
            while (is_digit(peek(lexer, 0))) lexer->position++;
        }
    } else if (base == 16 && ((peek(lexer, 0) == '.' && peek(lexer, 1) != '.') ||
                              peek(lexer, 0) == 'p' || peek(lexer, 0) == 'P')) {
        is_float = true; /* 0x1.8p1 */
        if (peek(lexer, 0) == '.') lexer->position++;
        while (hex_value(peek(lexer, 0)) >= 0) lexer->position++;
        if (peek(lexer, 0) != 'p' && peek(lexer, 0) != 'P') {
            fail(lexer, token, "hex float needs an exponent 'p'");
            return;
        }
        lexer->position++;
        if (peek(lexer, 0) == '+' || peek(lexer, 0) == '-') lexer->position++;
        if (!is_digit(peek(lexer, 0))) {
            fail(lexer, token, "hex float needs exponent digits");
            return;
        }
        while (is_digit(peek(lexer, 0))) lexer->position++;
    }

    if (is_float) {
        token->kind = TOKEN_FLOAT;
        token->float_value = parse_double(lexer, start, (size_t)(lexer->position - start));
        return;
    }
    if (token->negative) {
        Int128 limit = {0, (uint64_t)1 << 63};
        if (int128_compare(value, limit) > 0) overflow = true;
        if (value.low == 0 && value.high == 0) token->negative = false;
        value = int128_negate(value);
    }
    if (overflow) {
        fail(lexer, token, "integer constant does not fit in 128 bits");
        return;
    }
    token->kind = TOKEN_INT;
    token->value = value;
}

static void lex_name(Lexer *lexer, Token *token, int kind) {
    const char *start;
    lexer->position++; /* prefix */
    if (kind == TOKEN_GLOBAL && peek(lexer, 0) == '"') {
        lex_string(lexer, token, kind);
        if (token->kind != TOKEN_EOF && (!token->length || memchr(token->text, 0, token->length)))
            fail(lexer, token, "bad quoted symbol name");
        return;
    }
    start = lexer->position;
    while (lexer->position < lexer->end && is_name((unsigned char)*lexer->position))
        lexer->position++;
    if (lexer->position == start) {
        fail(lexer, token, "expected a name after the prefix");
        return;
    }
    token->kind = kind;
    set_text(lexer, token, start, (size_t)(lexer->position - start));
}

static void lex_one(Lexer *lexer, Token *token) {
    int character, punctuation = 0;

    for (;;) {
        character = peek(lexer, 0);
        if (character == ' ' || character == '\t' || character == '\r')
            lexer->position++;
        else if (character == '#')
            while (lexer->position < lexer->end && *lexer->position != '\n') lexer->position++;
        else if (character == '\n' && lexer->depth > 0) {
            lexer->position++;
            lexer->line++;
            lexer->line_start = lexer->position;
        } else
            break;
    }

    memset(token, 0, sizeof *token);
    token->text = "";
    token->line = lexer->line;
    token->column = (uint32_t)(lexer->position - lexer->line_start) + 1;
    if (lexer->position >= lexer->end) {
        token->kind = TOKEN_EOF;
        return;
    }

    if (character == '\n') {
        lexer->position++;
        lexer->line++;
        lexer->line_start = lexer->position;
        token->kind = TOKEN_NEWLINE;
    } else if ((character == 'c' || character == 's') && peek(lexer, 1) == '"') {
        lexer->position++;
        lex_string(lexer, token, character == 'c' ? TOKEN_C_STRING : TOKEN_STR_LITERAL);
    } else if (is_alpha(character)) {
        const char *start = lexer->position;
        while (lexer->position < lexer->end && (is_alpha((unsigned char)*lexer->position) ||
                                                is_digit((unsigned char)*lexer->position)))
            lexer->position++;
        token->kind = TOKEN_IDENT;
        set_text(lexer, token, start, (size_t)(lexer->position - start));
    } else if (is_digit(character) || character == '-') {
        lex_number(lexer, token);
    } else if (character == '%') {
        lex_name(lexer, token, TOKEN_LOCAL);
    } else if (character == '$') {
        lex_name(lexer, token, TOKEN_GLOBAL);
    } else if (character == '@') {
        lex_name(lexer, token, TOKEN_LABEL);
    } else if (character == '"') {
        lex_string(lexer, token, TOKEN_STRING);
    } else if (character == ':' && is_name(peek(lexer, 1)) && lexer->previous != TOKEN_INT &&
               lexer->previous != TOKEN_LABEL) {
        /* ':Point' is a type name; after a number or a label ':' is punctuation */
        lex_name(lexer, token, TOKEN_TYPENAME);
    } else {
        switch (character) {
        case '(': punctuation = TOKEN_LPAREN; break;
        case ')': punctuation = TOKEN_RPAREN; break;
        case '[': punctuation = TOKEN_LBRACKET; break;
        case ']': punctuation = TOKEN_RBRACKET; break;
        case '{': punctuation = TOKEN_LBRACE; break;
        case '}': punctuation = TOKEN_RBRACE; break;
        case ',': punctuation = TOKEN_COMMA; break;
        case ':': punctuation = TOKEN_COLON; break;
        case '=': punctuation = TOKEN_EQUALS; break;
        case '+': punctuation = TOKEN_PLUS; break;
        case '.':
            if (peek(lexer, 1) == '.') {
                punctuation = TOKEN_DOTDOT;
                lexer->position++;
                if (peek(lexer, 1) == '.') {
                    punctuation = TOKEN_ELLIPSIS;
                    lexer->position++;
                }
            }
            break;
        default: break;
        }
        if (!punctuation) {
            fail(lexer, token, "unexpected character");
            return;
        }
        if (character == '(' || character == '[') lexer->depth++;
        if ((character == ')' || character == ']') && lexer->depth) lexer->depth--;
        lexer->position++;
        token->kind = punctuation;
    }
}

void lexer_next(Lexer *lexer, Token *token) {
    if (!lexer->failed) lex_one(lexer, token);
    if (lexer->failed) {
        token->kind = TOKEN_EOF;
        token->text = "";
        token->length = 0;
    }
    lexer->previous = token->kind;
}
