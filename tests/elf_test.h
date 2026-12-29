/* Linux runtime inputs and ELF checks for the test executables. */
#ifndef TEST_ELF_H
#define TEST_ELF_H

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <string.h>

#include "../src/files.h"
#include "../src/link/link.h"

#define PATH_LIMIT 512

#if defined(__linux__) && defined(__x86_64__)
#define X64_LINUX 1
#else
#define X64_LINUX 0
#endif

#ifndef _WIN32
typedef struct {
    const char *name;
    char *data;
    size_t length;
} RuntimeFile;

static inline const char *const *runtime_names(IrTarget target) {
    static const char *const x64[] = {"crt1.o", "crti.o", "libgcc.a", "libgcc_eh.a", "libc.a", "crtn.o", NULL};
    static const char *const x86[] = {"crt1.o", "libgcc.a", "libc.so.6", "ld-linux.so.2", NULL};
    static const char *const arm64[] = {
        "crt1.o", "crti.o", "crtbeginT.o", "libc.a", "libgcc.a", "libgcc_eh.a", "crtend.o", "crtn.o", NULL
    };
    static const char *const riscv[] = {"crt1.o", "crti.o", "libc.so.6", "libgcc.a", "crtn.o", NULL};
    switch (target) {
    case IR_TARGET_X86_64_LINUX: return x64;
    case IR_TARGET_X86_32_LINUX: return x86;
    case IR_TARGET_AARCH64_LINUX: return arm64;
    case IR_TARGET_RISCV64_LINUX: return riscv;
    default: return NULL;
    }
}

static inline void free_runtime(RuntimeFile *files) {
    if (!files) return;
    for (RuntimeFile *file = files; file->name; file++) free(file->data);
    free(files);
}

/* Read the toolchain files once for the whole suite. The linker borrows
 * their bytes while resolving archive members. */
static inline RuntimeFile *load_runtime(const char *const *names) {
    const char *compiler = getenv("CC");
    size_t count = 0;
    while (names[count]) count++;
    RuntimeFile *files = calloc(count + 1, sizeof *files);
    if (!files) abort();
    for (size_t index = 0; index < count; index++) {
        char command[PATH_LIMIT], path[PATH_LIMIT] = {0};
        const char *name = names[index];
        snprintf(command, sizeof command, "%s -print-file-name=%s", compiler ? compiler : "cc", name);
        FILE *pipe = popen(command, "r");
        if (pipe) {
            if (fgets(path, sizeof path, pipe)) path[strcspn(path, "\r\n")] = 0;
            if (pclose(pipe) != 0) path[0] = 0;
        }
        /* An unresolved query echoes the bare filename. */
        files[index].name = name;
        if (*path && strcmp(path, name)) files[index].data = read_input(path, &files[index].length);
        if (!files[index].data) {
            fprintf(stderr, "cannot load %s via %s\n", name, command);
            free_runtime(files);
            return NULL;
        }
    }
    return files;
}

static inline bool write_elf(Linker *linker, const char *path, const RuntimeFile *runtime) {
    char *output = NULL;
    size_t length = 0;
    if (runtime) {
        for (const RuntimeFile *file = runtime; file->name; file++) {
            const char *name = file->name;
            if (strstr(name, ".a")) linker_add_archive(linker, name, file->data, file->length);
            else if (strstr(name, ".so")) linker_add_shared(linker, name, file->data, file->length, false);
            else linker_add_object(linker, name, file->data, file->length);
        }
    }
    const char *error = linker->error;
    if (!error) error = linker_layout(linker, runtime ? "_start" : NULL, &output, &length);
    if (error) fprintf(stderr, "%s: link: %s\n", path, error);
    bool ok = !error && write_link_output(path, output, length, !runtime);
    free(output);
    return ok;
}

static inline char *compile_object(const char *path, IrTarget target, size_t *length) {
    size_t source_length;
    char *source = read_input(path, &source_length);
    IrError error = {0};
    char *output = NULL;
    if (!source) return NULL;
    IrModule *module = ir_parse(source, source_length, &error);
    free(source);
    if (module && ir_verify(module, &error) && ir_optimize(module, &error))
        output = ir_compile_object(module, target, length, &error);
    if (!output) printf("%s:%u: %s\n", path, (unsigned)error.line, error.message);
    ir_module_free(module);
    return output;
}

static inline bool check_output(const char *command, const char *expected) {
    char actual[128];
    FILE *pipe = popen(command, "r");
    if (!pipe) return false;
    size_t count = fread(actual, 1, sizeof actual, pipe);
    int status = pclose(pipe);
    if (status || count != strlen(expected) || memcmp(actual, expected, count)) {
        fprintf(stderr, "%s (exit %d): expected %sreceived %.*s\n", command, status, expected, (int)count, actual);
        return false;
    }
    return true;
}
#endif
#endif
