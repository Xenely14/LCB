/* File I/O shared by the driver and the standalone test runners. */
#ifndef FILES_H
#define FILES_H

#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "ir/ir.h"

typedef struct {
    const char *path;
    FILE *stream;
} InputFile;

/* Keep a successful search open until the caller reads the file. */
static inline InputFile open_input(const char *path) {
    return (InputFile){path, fopen(path, "rb")};
}

/* Archives may retain many small members. Grow by bytes read, also for pipes. */
static inline char *read_file(InputFile input, size_t *length) {
    FILE *file = input.stream;
    Buffer bytes = {0};
    char chunk[16384];
    size_t count;
    if (!file) {
        fprintf(stderr, "error: cannot open %s\n", input.path);
        return NULL;
    }
    do {
        count = fread(chunk, 1, sizeof chunk, file);
        buffer_put(&bytes, chunk, count);
    } while (count == sizeof chunk);
    if (ferror(file)) {
        fprintf(stderr, "error: cannot read %s\n", input.path);
        free(bytes.data);
        bytes.data = NULL;
        bytes.length = 0;
    }
    fclose(file);
    *length = bytes.length;
    return bytes.data;
}

static inline char *read_input(const char *path, size_t *length) {
    return read_file(open_input(path), length);
}

static inline int write_output(const char *path, const char *text, size_t length) {
    FILE *file = path ? fopen(path, "wb") : stdout;
    int succeeded = file && fwrite(text, 1, length, file) == length;
    if (file && (path ? fclose(file) : fflush(file)) != 0) succeeded = 0;
    if (!succeeded) fprintf(stderr, "error: cannot write %s\n", path ? path : "output");
    return succeeded;
}

static inline bool write_link_output(const char *path, const char *image, size_t length, bool shared) {
    if (!write_output(path, image, length)) return false;
#ifndef _WIN32
    if (!shared) {
        struct stat info;
        if (stat(path, &info) || chmod(path, (info.st_mode & 0777) | ((info.st_mode & 0444) >> 2))) {
            fprintf(stderr, "error: cannot make %s executable\n", path);
            return false;
        }
    }
#else
    (void)shared;
#endif
    return true;
}

#endif
