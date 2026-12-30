/* File I/O shared by the driver and the standalone test runners. */
#ifndef FILES_H
#define FILES_H

#include <stdio.h>
#include <stdlib.h>

#include "ir/ir.h"

typedef struct {
    const char *path;
    FILE *stream;
} InputFile;

/* Keep a successful search open until the caller reads the file. */
static inline InputFile open_input(const char *path) {
    return (InputFile){path, fopen(path, "rb")};
}

/* The returned buffer ends in a NUL outside the byte count, even for pipes. */
char *read_file(InputFile input, size_t *length);
int write_output(const char *path, const char *text, size_t length);
bool write_link_output(const char *path, const char *image, size_t length, bool shared);

static inline char *read_input(const char *path, size_t *length) {
    return read_file(open_input(path), length);
}

#endif
