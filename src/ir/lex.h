/* IR lexer: splits the text into tokens. */
#ifndef LEX_H
#define LEX_H

#include "ir.h"

enum {
    TOKEN_EOF,
    TOKEN_NEWLINE,
    TOKEN_IDENT,    /* add, i32, fn */
    TOKEN_LOCAL,    /* %x */
    TOKEN_GLOBAL,   /* $x */
    TOKEN_LABEL,    /* @x */
    TOKEN_TYPENAME, /* :x */
    TOKEN_INT,
    TOKEN_FLOAT,
    TOKEN_STRING,      /* "..." */
    TOKEN_C_STRING,    /* c"..." */
    TOKEN_STR_LITERAL, /* s"..." */
    TOKEN_LPAREN,
    TOKEN_RPAREN,
    TOKEN_LBRACKET,
    TOKEN_RBRACKET,
    TOKEN_LBRACE,
    TOKEN_RBRACE,
    TOKEN_COMMA,
    TOKEN_COLON,
    TOKEN_EQUALS,
    TOKEN_PLUS,
    TOKEN_DOTDOT,
    TOKEN_ELLIPSIS
};

typedef struct {
    int kind;
    const char
        *text; /* name without prefix, or string; NUL-terminated, valid until the next token */
    uint32_t length;
    uint32_t line;
    uint32_t column;
    Int128 value; /* TOKEN_INT: already in two's complement */
    bool negative;
    double float_value;
} Token;

typedef struct {
    const char *position;
    const char *end;
    const char *line_start;
    uint32_t line;
    int depth;     /* ( ) and [ ] nesting: newlines inside them are ignored */
    int previous;  /* kind of the previous token */
    Buffer buffer; /* text of the current token; released by the caller */
    IrError *error;
    bool failed; /* after the first error the lexer only yields end of file */
} Lexer;

void lexer_init(Lexer *lexer, const char *source, size_t length, IrError *error);
void lexer_next(Lexer *lexer, Token *token);

#endif
