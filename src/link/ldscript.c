/* GNU ld library stubs, such as glibc's libc.so and GCC's libgcc_s.so. */
#include <ctype.h>
#include <string.h>

#include "ldscript.h"

enum { SCRIPT_END, SCRIPT_WORD, SCRIPT_QUOTED, SCRIPT_INVALID };
enum { MAX_GROUP_DEPTH = 32 };

typedef struct {
    const char *cursor, *end, *word;
    size_t length;
    int token;
} ScriptLexer;

static bool comment_start(const ScriptLexer *lexer) {
    return lexer->end - lexer->cursor >= 2 && lexer->cursor[0] == '/' && lexer->cursor[1] == '*';
}

static void next(ScriptLexer *lexer) {
    lexer->token = SCRIPT_INVALID;
    for (;;) {
        while (lexer->cursor != lexer->end && isspace((unsigned char)*lexer->cursor)) lexer->cursor++;
        if (!comment_start(lexer)) break;
        lexer->cursor += 2;
        while (lexer->end - lexer->cursor >= 2 &&
               !(lexer->cursor[0] == '*' && lexer->cursor[1] == '/')) lexer->cursor++;
        if (lexer->end - lexer->cursor < 2) return;
        lexer->cursor += 2;
    }
    if (lexer->cursor == lexer->end) {
        lexer->token = SCRIPT_END;
        return;
    }
    if (*lexer->cursor && strchr("(),;", *lexer->cursor)) {
        lexer->token = *lexer->cursor++;
        return;
    }
    if (*lexer->cursor == '"') {
        lexer->word = ++lexer->cursor;
        while (lexer->cursor != lexer->end && *lexer->cursor && *lexer->cursor != '"') lexer->cursor++;
        if (lexer->cursor == lexer->end || !*lexer->cursor) return;
        lexer->length = (size_t)(lexer->cursor++ - lexer->word);
        lexer->token = SCRIPT_QUOTED;
    } else {
        lexer->word = lexer->cursor;
        while (lexer->cursor != lexer->end && *lexer->cursor && !isspace((unsigned char)*lexer->cursor) &&
               !strchr("(),;\"", *lexer->cursor) && !comment_start(lexer)) lexer->cursor++;
        lexer->length = (size_t)(lexer->cursor - lexer->word);
        if (lexer->length) lexer->token = SCRIPT_WORD;
    }
}

static bool keyword(const ScriptLexer *lexer, const char *name) {
    return lexer->token == SCRIPT_WORD && lexer->length == strlen(name) &&
           !memcmp(lexer->word, name, lexer->length);
}

static bool word(const ScriptLexer *lexer) {
    return (lexer->token == SCRIPT_WORD || lexer->token == SCRIPT_QUOTED) && lexer->length;
}

static bool read_inputs(ScriptLexer *lexer, Arena *arena, LibraryScript *script,
                        bool as_needed, unsigned depth) {
    if (depth == MAX_GROUP_DEPTH || lexer->token != '(') return false;
    next(lexer);
    while (lexer->token != ')') {
        if (lexer->token == ',') {
            next(lexer);
        } else if (keyword(lexer, "AS_NEEDED")) {
            next(lexer);
            if (!read_inputs(lexer, arena, script, true, depth + 1)) return false;
        } else if (word(lexer)) {
            ScriptInput input = {arena_strndup(arena, lexer->word, lexer->length), as_needed};
            VECTOR_PUSH(arena, script->inputs, input);
            next(lexer);
        } else {
            return false;
        }
    }
    next(lexer);
    return true;
}

const char *read_library_script(Arena *arena, LibraryScript *script, const char *data, size_t length) {
    ScriptLexer lexer = {.cursor = data, .end = data + length};
    static const char invalid[] = "invalid GNU library script";

    next(&lexer);
    while (lexer.token != SCRIPT_END) {
        if (keyword(&lexer, "INPUT") || keyword(&lexer, "GROUP")) {
            next(&lexer);
            if (!read_inputs(&lexer, arena, script, false, 0)) return invalid;
        } else if (keyword(&lexer, "OUTPUT_FORMAT") || keyword(&lexer, "OUTPUT_ARCH")) {
            /* The object and library readers check the actual input format. */
            next(&lexer);
            if (lexer.token != '(') return invalid;
            next(&lexer);
            while (word(&lexer) || lexer.token == ',') next(&lexer);
            if (lexer.token != ')') return invalid;
            next(&lexer);
        } else if (lexer.token == ';') {
            next(&lexer);
        } else {
            return lexer.token == SCRIPT_INVALID ? invalid : "unsupported GNU library script directive";
        }
    }
    return script->inputs.length ? NULL : "GNU library script has no inputs";
}
