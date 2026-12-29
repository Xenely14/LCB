#ifndef LDSCRIPT_H
#define LDSCRIPT_H

#include "ir/ir.h"

typedef struct {
    const char *name;
    bool as_needed;
} ScriptInput;

typedef struct { VECTOR(ScriptInput) inputs; } LibraryScript;

/* Reads the file redirects used by GNU toolchain library stubs. */
const char *read_library_script(Arena *arena, LibraryScript *script, const char *data, size_t length);

#endif
