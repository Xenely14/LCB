/* Compiles and links each test program, then compares its output with the
 * comment at the top of the IR file.
 *
 *   # Output:        the "#   text" lines that follow are the expected output
 *   # Target: names  run only on these space-separated targets
 *   # Skip: reason   do not run
 *
 * CC selects the compiler. TEST_TARGET selects the backend target, and
 * TEST_RUNNER can prefix execution with an emulator command. Files go to build/run. */
#include "elf_test.h"

#ifdef _WIN32
#define DEFAULT_COMPILER "zig cc"
#define OUTPUT_PREFIX "build\\run\\"
#define PROGRAM_SUFFIX ".exe"
#else
#define DEFAULT_COMPILER "cc"
#define OUTPUT_PREFIX "build/run/"
#define PROGRAM_SUFFIX ""
#endif

typedef struct {
    IrTarget target;
    const char *target_name, *compiler, *runner;
    bool object;
#ifndef _WIN32
    RuntimeFile *runtime;
#endif
} RunOptions;

/* Normalize CRLF in place without limiting the size of an IR program. */
static char *read_text(const char *path) {
    size_t length;
    char *text = read_input(path, &length);
    if (!text) return NULL;
    if (memchr(text, 0, length)) {
        fprintf(stderr, "%s: unexpected zero byte in text file\n", path);
        free(text);
        return NULL;
    }
    size_t used = 0;
    for (size_t index = 0; index < length; index++)
        if (text[index] != '\r') text[used++] = text[index];
    text[used] = 0;
    return text;
}

/* The text after "# name:" at the start of a line, or NULL. */
static const char *header(const char *source, const char *name) {
    char prefix[32];
    const char *line = source;
    size_t length = (size_t)snprintf(prefix, sizeof prefix, "# %s:", name);
    while (line) {
        if (!strncmp(line, prefix, length)) return line + length;
        line = strchr(line, '\n');
        if (line) line++;
    }
    return NULL;
}

static bool matches_target(const char *list, const char *target) {
    size_t target_length = strlen(target);
    if (!list) return true;
    for (;;) {
        size_t length;
        list += strspn(list, " \t");
        length = strcspn(list, " \t\n");
        if (!length) return false;
        if (length == target_length && !strncmp(list, target, length)) return true;
        list += length;
    }
}

/* The "#   text" lines after "# Output:". */
static void expected_output(const char *lines, char *expected) {
    size_t used = 0;
    const char *line = strchr(lines, '\n');
    while (line && !strncmp(line + 1, "#   ", 4)) {
        const char *text = line + 5;
        line = strchr(text, '\n');
        if (!line) break;
        memcpy(expected + used, text, (size_t)(line - text) + 1);
        used += (size_t)(line - text) + 1;
    }
    expected[used] = 0;
}

static bool enabled(const char *name) {
    const char *value = getenv(name);
    return value && !strcmp(value, "1");
}

#ifndef _WIN32
static bool link_with_own_linker(const RunOptions *options, const char *object_path, const char *program_path) {
    Arena arena = {0};
    Linker linker;
    size_t length;
    char *object = read_input(object_path, &length);
    if (!object) return false;
    linker_init(&linker, &arena, options->target);
    linker_add_object(&linker, object_path, object, length);
    bool ok = write_elf(&linker, program_path, options->runtime);
    linker_free(&linker);
    free(object);
    arena_free(&arena);
    return ok;
}
#endif

static int write_code(const RunOptions *options, const char *source, const char *source_path,
                      const char *name, int name_length, char *code_path,
                      int optimize, int *wrote_object) {
    IrError error = {0};
    IrModule *module = ir_parse(source, strlen(source), &error);
    char *output = NULL;
    size_t length = 0;
    int written = 0;

    *wrote_object = 0;
    if (module && ir_verify(module, &error) &&
        (!optimize || ir_optimize_for_target(module, options->target, &error))) {
        if (options->object) {
            output = ir_compile_object(module, options->target, &length, &error);
            if (output) *wrote_object = 1;
            else if (strstr(error.message, "inline asm")) { /* Use the target assembler. */
                error = (IrError){0};
                output = ir_compile(module, options->target, &length, &error);
            }
        } else {
            output = ir_compile(module, options->target, &length, &error);
        }
    }
    if (!output) {
        printf("%s:%u: %s\n", source_path, (unsigned)error.line, error.message);
    } else {
        snprintf(code_path, PATH_LIMIT, "%s%.*s%s", OUTPUT_PREFIX, name_length, name,
                 *wrote_object ? ".o" : ".s");
        written = write_output(code_path, output, length);
    }
    free(output);
    ir_module_free(module);
    return written;
}

/* Returns 0 if the program failed or printed something unexpected. */
static int run_program(const RunOptions *options, const char *path, const char *source, char *expected) {
    char assembly_path[PATH_LIMIT], program_path[PATH_LIMIT], output_path[PATH_LIMIT];
    char command[3 * PATH_LIMIT];
    const char *name = path, *cursor, *output, *reason;
    int name_length, optimize, wrote_object;

    reason = header(source, "Skip");
    if (reason) {
        printf("%s: skipped,%.*s\n", path, (int)strcspn(reason, "\n"), reason);
        return 1;
    }
    if (!matches_target(header(source, "Target"), options->target_name)) return 1;
    output = header(source, "Output");
    if (!output) return 1; /* not a program to run */
    expected_output(output, expected);

    for (cursor = path; *cursor; cursor++)
        if (*cursor == '/' || *cursor == '\\') name = cursor + 1;
    name_length = (int)strcspn(name, ".");
    snprintf(program_path, PATH_LIMIT, "%s%.*s%s", OUTPUT_PREFIX, name_length, name,
             PROGRAM_SUFFIX);
    snprintf(output_path, PATH_LIMIT, "%s%.*s.txt", OUTPUT_PREFIX, name_length, name);
    for (optimize = 0; optimize < 2; optimize++) {
        if (!write_code(options, source, path, name, name_length, assembly_path,
                        optimize, &wrote_object)) return 0;
#ifndef _WIN32
        if (options->runtime) {
            char fallback_object[PATH_LIMIT];
            const char *object_path = assembly_path;
            if (!wrote_object) {
                snprintf(fallback_object, PATH_LIMIT, "%s%.*s.o", OUTPUT_PREFIX, name_length, name);
                snprintf(command, sizeof command, "%s -c -o %s %s", options->compiler, fallback_object, assembly_path);
                if (system(command) != 0) {
                    printf("%s: cannot assemble: %s\n", path, command);
                    return 0;
                }
                object_path = fallback_object;
            }
            if (!link_with_own_linker(options, object_path, program_path)) return 0;
        } else
#endif
        {
            snprintf(command, sizeof command, "%s -o %s %s", options->compiler, program_path,
                     assembly_path);
            if (system(command) != 0) {
                printf("%s: cannot build: %s\n", path, command);
                return 0;
            }
        }
        if (options->runner)
            snprintf(command, sizeof command, "%s %s > %s", options->runner, program_path, output_path);
        else
            snprintf(command, sizeof command, "%s > %s", program_path, output_path);
        char *actual = system(command) ? NULL : read_text(output_path);
        if (!actual) {
            printf("%s: the program failed at -O%d\n", path, optimize);
            return 0;
        }
        if (strcmp(actual, expected)) {
            printf("%s: at -O%d printed\n%s--- expected\n%s---\n", path, optimize, actual, expected);
            free(actual);
            return 0;
        }
        free(actual);
    }
    printf("%s: ok\n", path);
    return 1;
}

int main(int argc, char **argv) {
    RunOptions options = {0};
    int index, failures = 0;
    const char *target = getenv("TEST_TARGET");
    const char *compiler = getenv("CC");
    const char *runner = getenv("TEST_RUNNER");

    options.target = ir_host_target();
    if (target && *target && !ir_parse_target(target, &options.target)) {
        fprintf(stderr, "unknown TEST_TARGET '%s'\n", target);
        return 2;
    }
    options.target_name = ir_target_name(options.target);
    if (!options.target_name) {
        printf("programs skipped: set TEST_TARGET to run on this host\n");
        return 0;
    }
    options.compiler = compiler ? compiler : DEFAULT_COMPILER;
    options.runner = runner && *runner ? runner : NULL;
    options.object = enabled("LCB_OBJECT") && !ir_target_is_windows(options.target) &&
                     !ir_target_is_macos(options.target);
#ifndef _WIN32
    if (options.object && enabled("LCB_OWN_LINKER") && runtime_names(options.target)) {
        options.runtime = load_runtime(runtime_names(options.target));
        if (!options.runtime) return 1;
    }
#endif
    for (index = 1; index < argc; index++) {
        char *source = read_text(argv[index]);
        char *expected = source ? malloc(strlen(source) + 1) : NULL;
        if (source && !expected) abort();
        if (!source || !run_program(&options, argv[index], source, expected)) failures++;
        free(expected);
        free(source);
    }
#ifndef _WIN32
    free_runtime(options.runtime);
#endif
    if (failures) printf("FAILED: %d\n", failures);
    return failures != 0;
}
