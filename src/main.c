/* Command line driver for compilation and linking. */
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "codegen/codegen.h"
#include "files.h"
#include "link/ldscript.h"
#include "link/link.h"
#include "link/pelink.h"

typedef struct {
    const char *name;
    bool library;
} Input;

typedef struct {
    Input *inputs;
    const char **library_dirs;
    int input_count, library_dir_count;
    const char *output, *entry, *sysroot;
    IrTarget target;
    int optimize;
    bool print, check, object, link, shared, archive, standalone, general_dynamic_tls;
} Options;

static const char *rooted_path(Arena *arena, const char *root, const char *path) {
    size_t length = strlen(root);
    char *result, *tail;

    while (*path == '/' || *path == '\\') path++;
    result = arena_alloc(arena, length + strlen(path) + 2);
    memcpy(result, root, length);
    tail = result + length;
    if (tail[-1] != '/' && tail[-1] != '\\') *tail++ = '/';
    for (; *path; path++) *tail++ = *path == '\\' ? '/' : *path;
    *tail = 0;
    return result;
}

static bool expand_path(Arena *arena, const char *root, const char **path) {
    const char *name = *path;
    if (*name != '=') return true;
    if (!root || !name[1]) {
        fprintf(stderr, "error: expected --sysroot DIR and a nonempty =path\n");
        return false;
    }
    *path = rooted_path(arena, root, name + 1);
    return true;
}

static bool resolve_paths(Options *options, Arena *arena) {
    const char *root = options->sysroot;
    int index;
    if (root && !*root) return false;
    for (index = 0; index < options->library_dir_count; index++)
        if (!expand_path(arena, root, &options->library_dirs[index])) return false;
    for (index = 0; index < options->input_count; index++) {
        Input *input = &options->inputs[index];
        if (!input->library && !expand_path(arena, root, &input->name)) return false;
    }
    if (root) {
        options->library_dirs[options->library_dir_count++] = rooted_path(arena, root, "lib");
        options->library_dirs[options->library_dir_count++] = rooted_path(arena, root, "usr/lib");
    }
    return true;
}

static int parse_options(int argc, char **argv, Options *options, Arena *arena) {
    int index;
    bool library_options = false;
    memset(options, 0, sizeof *options);
    options->inputs = arena_alloc(arena, (size_t)argc * sizeof *options->inputs);
    options->library_dirs = arena_alloc(arena, ((size_t)argc + 2) * sizeof *options->library_dirs);
    options->optimize = -1; /* chosen below */
    options->target = ir_host_target();
    if (!ir_target_name(options->target)) options->target = IR_TARGET_X86_64_LINUX;
    for (index = 1; index < argc; index++) {
        const char *arg = argv[index];
        if (!strcmp(arg, "--print")) options->print = true;
        else if (!strcmp(arg, "--check")) options->check = true;
        else if (!strcmp(arg, "--object")) options->object = true;
        else if (!strcmp(arg, "--link")) options->link = true;
        else if (!strcmp(arg, "--standalone")) options->standalone = true;
        else if (!strcmp(arg, "--archive")) options->archive = true;
        else if (!strcmp(arg, "--shared")) options->shared = true;
        else if (!strcmp(arg, "--tls-model=general-dynamic")) options->general_dynamic_tls = true;
        else if (!strcmp(arg, "--entry") && index + 1 < argc) options->entry = argv[++index];
        else if (!strcmp(arg, "-O0") || !strcmp(arg, "-O1")) options->optimize = arg[2] - '0';
        else if (!strcmp(arg, "-o") && index + 1 < argc) options->output = argv[++index];
        else if (!strcmp(arg, "--target") && index + 1 < argc) {
            if (!ir_parse_target(argv[++index], &options->target)) return 0;
        } else if (strcmp(arg, "--sysroot") == 0 && index + 1 < argc && argv[index + 1][0] != '-') {
            options->sysroot = argv[++index];
        } else if (strncmp(arg, "--sysroot=", 10) == 0) {
            options->sysroot = arg + 10;
        } else if (arg[0] == '-' && (arg[1] == 'L' || arg[1] == 'l')) {
            bool library = arg[1] == 'l';
            const char *value = arg + 2;
            if (!*value) {
                if (index + 1 == argc || argv[index + 1][0] == '-') return 0;
                value = argv[++index];
            }
            if (!*value || (library && !strcmp(value, ":"))) return 0;
            if (library) options->inputs[options->input_count++] = (Input){value, true};
            else options->library_dirs[options->library_dir_count++] = value;
            library_options = true;
        } else if (arg[0] != '-')
            options->inputs[options->input_count++] = (Input){arg, false};
        else
            return 0;
    }
    if (options->print + options->check + options->object + options->archive + options->link > 1) return 0;
    if ((library_options || options->sysroot || options->shared || options->entry) && !options->link) return 0;
    if (options->standalone && (!options->link || options->shared || options->entry)) return 0;
    if (options->link && !resolve_paths(options, arena)) return 0;
    /* code is optimized by default, printed text is shown as written */
    if (options->optimize < 0) options->optimize = !options->print;
    if (options->general_dynamic_tls) {
        if (options->check || options->print) return 0;
        if (!ir_target_is_x64_elf(options->target) && options->target != IR_TARGET_AARCH64_LINUX &&
            options->target != IR_TARGET_RISCV64_LINUX)
            return 0;
    }
    if (options->shared && options->entry && !ir_target_is_windows(options->target)) return 0;
    return options->link || options->archive ? options->input_count > 0 : options->input_count == 1;
}

static void report(const char *path, const IrError *error) {
    fprintf(stderr, "%s:%u:", path, (unsigned)error->line);
    if (error->column) fprintf(stderr, "%u:", (unsigned)error->column);
    fprintf(stderr, " error: %s\n", error->message);
}

static bool valid_main(const IrModule *module, IrError *error) {
    const IrSymbol *symbol = ir_named_symbol(module, "main");
    if (!symbol || !ir_symbol_exported(symbol)) return true;
    const IrFunction *fn = symbol->function;
    if (fn && fn->return_type == IR_I32 && !fn->parameters.length && !fn->environment &&
        fn->calling_convention == IR_CONVENTION_C && !(fn->flags & IR_FUNCTION_VARIADIC)) return true;
    *error = (IrError){symbol->line, 0, "--standalone expects export fn i32 $main()"};
    return false;
}

static bool compile_input(const Options *options, const char *path, const char *source,
                          size_t length, char **output, size_t *output_length) {
    IrError error;
    IrModule *module = ir_parse(source, length, &error);
    IrTarget target = options->target;
    bool dynamic = options->shared || options->general_dynamic_tls;
    bool interposable = dynamic && (target == IR_TARGET_AARCH64_LINUX || target == IR_TARGET_RISCV64_LINUX);
    bool object = options->object || options->link || options->archive;
    ElfTlsModel tls = ELF_TLS_DEFAULT;
    bool succeeded = module && ir_verify(module, &error) &&
                     (!options->standalone || valid_main(module, &error));

    if (succeeded && !options->check && options->optimize) {
        if (options->print) succeeded = ir_optimize(module, &error);
        else if (interposable) succeeded = ir_optimize_for_elf_shared(module, target, &error);
        else succeeded = ir_optimize_for_target(module, target, &error);
    }
    if (succeeded && !options->check) {
        if (interposable || options->general_dynamic_tls) tls = ELF_TLS_GENERAL_DYNAMIC;
        else if (options->shared && ir_target_is_x64_elf(target)) tls = ELF_TLS_INITIAL_EXEC;
        *output = options->print ? ir_print(module, output_length)
                                 : ir_generate(module, target, tls, object, output_length, &error);
        succeeded = *output != NULL;
    }
    if (!succeeded) report(path, &error);
    ir_module_free(module);
    return succeeded;
}

static const char *input_basename(const char *path) {
    const char *name = path;
    for (; *path; path++)
        if (*path == '/' || *path == '\\') name = path + 1;
    return name;
}

static bool has_extension(const char *path, const char *suffix) {
    const char *extension = strrchr(path, '.');
    return extension && !strcmp(extension, suffix);
}

static char *read_object_input(const Options *options, InputFile input, size_t *length) {
    char *bytes = read_file(input, length);
    if (!bytes || !has_extension(input.path, ".ir")) return bytes;
    char *object = NULL;
    bool ok = compile_input(options, input.path, bytes, *length, &object, length);
    free(bytes);
    if (!ok) free(object);
    return ok ? object : NULL;
}

static int archive_inputs(const Options *options) {
    Arena arena = {0};
    ArchiveMember *members = calloc((size_t)options->input_count, sizeof *members);
    bool windows = ir_target_is_windows(options->target);
    const char *output = options->output ? options->output : windows ? "library.lib" : "library.a";
    int index, status = 1;
    if (!members) abort();
    for (index = 0; index < options->input_count; index++) {
        const char *path = options->inputs[index].name, *name = input_basename(path);
        members[index].data = read_object_input(options, open_input(path), &members[index].length);
        if (!members[index].data) break;
        if (has_extension(path, ".ir"))
            name = arena_printf(&arena, "%.*s%s", (int)(strlen(name) - 3), name, windows ? ".obj" : ".o");
        members[index].name = name;
    }
    if (index == options->input_count) {
        size_t length;
        char *bytes;
        const char *error = ar_write(options->target, members, (uint32_t)options->input_count, &bytes, &length);
        if (error) {
            fprintf(stderr, "archive error: %s\n", error);
        } else {
            status = !write_output(output, bytes, length);
            free(bytes);
        }
    }
    while (index) free((void *)members[--index].data);
    free(members);
    arena_free(&arena);
    return status;
}

/* Try target spellings in each directory before moving on to the next. */
static InputFile find_library(const Options *options, Arena *arena, const char *name, bool literal) {
    static const char *const elf[] = {"%s/lib%s.so", "%s/lib%s.a", NULL};
    static const char *const macho[] = {"%s/lib%s.dylib", "%s/lib%s.tbd", "%s/lib%s.a", NULL};
    static const char *const pe[] = {"%s/%s.lib", "%s/lib%s.dll.a", "%s/lib%s.a", "%s/lib%s.lib",
                                     "%s/%s.dll", "%s/lib%s.dll", NULL};
    static const char *const exact[] = {"%s/%s", NULL};
    const char *const *spellings = literal || *name == ':' ? exact
                                 : ir_target_is_windows(options->target) ? pe
                                 : ir_target_is_macos(options->target) ? macho : elf;
    if (!literal && *name == ':') name++;
    Buffer path = {0};
    InputFile input = {0};
    for (int index = 0; index < options->library_dir_count && !input.stream; index++) {
        for (const char *const *format = spellings; *format; format++) {
            path.length = 0;
            buffer_printf(&path, *format, options->library_dirs[index], name);
            input.stream = fopen(path.data, "rb");
            if (input.stream) {
                input.path = arena_strndup(arena, path.data, path.length);
                break;
            }
        }
    }
    free(path.data);
    return input;
}

typedef struct {
    const Options *options;
    Arena *arena;
    Linker *linker;
    PeLinker *pe;
    VECTOR(char *) archives;
} LinkInputs;

enum { MAX_LIBRARY_SCRIPT_DEPTH = 32 };

static InputFile script_input(const LinkInputs *inputs, const char *script, const char *name) {
    Arena *arena = inputs->arena;
    const char *root = inputs->options->sysroot;
    if (name[0] == '-' && name[1] == 'l')
        return find_library(inputs->options, arena, name + 2, false);
    if (name[0] == '=' || (name[0] == '/' && root)) {
        if (!root) return (InputFile){0};
        return open_input(rooted_path(arena, root, name + (name[0] == '=')));
    }
    if (name[0] == '/' || name[0] == '\\' || name[1] == ':') return open_input(name);
    int prefix = (int)(input_basename(script) - script);
    if (prefix) {
        InputFile sibling = open_input(arena_printf(arena, "%.*s%s", prefix, script, name));
        if (sibling.stream) return sibling;
    }
    InputFile input = open_input(name);
    return input.stream ? input : find_library(inputs->options, arena, name, true);
}

static bool load_link_input(LinkInputs *inputs, InputFile file, bool as_needed, unsigned depth);

static bool load_library_script(LinkInputs *inputs, const char *path, const char *bytes,
                                size_t length, bool as_needed, unsigned depth) {
    LibraryScript script = {0};
    const char *error = depth == MAX_LIBRARY_SCRIPT_DEPTH ? "GNU library scripts nested too deeply"
                                                        : read_library_script(inputs->arena, &script, bytes, length);
    uint32_t index;
    if (error) {
        fprintf(stderr, "%s: link error: %s\n", path, error);
        return false;
    }
    for (index = 0; index < script.inputs.length; index++) {
        ScriptInput input = script.inputs.data[index];
        InputFile file = script_input(inputs, path, input.name);
        if (!file.path) {
            fprintf(stderr, "%s: link error: cannot find script input %s\n", path, input.name);
            return false;
        }
        if (!load_link_input(inputs, file, as_needed || input.as_needed, depth + 1)) return false;
    }
    return true;
}

static bool load_link_input(LinkInputs *inputs, InputFile file, bool as_needed, unsigned depth) {
    IrTarget target = inputs->options->target;
    Linker *linker = inputs->linker;
    PeLinker *pe = inputs->pe;
    size_t length;
    const char *path = file.path;
    char *bytes = depth ? read_file(file, &length) : read_object_input(inputs->options, file, &length);
    if (!bytes) return false;
    bool archive = length >= 8 && !memcmp(bytes, "!<arch>\n", 8);
    bool elf = length >= 4 && !memcmp(bytes, "\177ELF", 4);
    bool macos = ir_target_is_macos(target);
    bool ok = true;
    if (archive) {
        /* Only archives borrow file bytes until resolution finishes. */
        VECTOR_PUSH(inputs->arena, inputs->archives, bytes);
        if (pe) pe_linker_add_archive(pe, path, bytes, length);
        else linker_add_archive(linker, path, bytes, length);
    } else if (pe) {
        if (length >= 2 && !memcmp(bytes, "MZ", 2))
            pe_linker_add_dll(pe, input_basename(path), bytes, length);
        else
            pe_linker_add_object(pe, path, bytes, length);
    } else if (!macos && !elf && length && !memchr(bytes, 0, length)) {
        ok = load_library_script(inputs, path, bytes, length, as_needed, depth);
    } else {
        bool shared = macos ? macho_is_dylib(bytes, length) || has_extension(path, ".tbd")
                            : elf && length >= 18 && bytes[5] == 1 && bytes[16] == 3 && !bytes[17];
        if (shared) linker_add_shared(linker, input_basename(path), bytes, length, as_needed);
        else linker_add_object(linker, path, bytes, length);
    }
    if (!archive) free(bytes);
    if (!ok) return false;
    const char *error = pe ? pe->error : linker->error;
    if (error) fprintf(stderr, "%s: link error: %s\n", path, error);
    return error == NULL;
}

/* The PE loader need not propagate a return value from the entry point
 * under emulation. Use the same ABI lowering as any other Win32 API call. */
static bool add_windows_start(LinkInputs *inputs) {
    PeDllExports kernel = {.name = "KERNEL32.dll"};
    const char *cc = inputs->pe->pe32 ? "cc(stdcall) " : "";
    Buffer source = {0};
    char *object;
    size_t length;
    buffer_printf(&source, "extern fn i32 $main()\nextern import fn %s$ExitProcess(i32)\n"
                  "export fn i32 $start() {\n@entry:\n  %%code = call i32 $main()\n"
                  "  call %s$ExitProcess(i32 %%code)\n  ret 0\n}\n", cc, cc);
    bool ok = compile_input(inputs->options, "<standalone>", source.data, source.length, &object, &length);
    free(source.data);
    if (!ok) return false;
    map_put(inputs->arena, &kernel.exports, "ExitProcess", sizeof "ExitProcess" - 1, 1);
    VECTOR_PUSH(inputs->arena, inputs->pe->libraries, kernel);
    inputs->pe->standalone = true;
    pe_linker_add_object(inputs->pe, "<standalone>", object, length);
    free(object);
    return true;
}

static int link_inputs(const Options *options) {
    bool windows = ir_target_is_windows(options->target);
    bool pe32 = ir_target_is_win32(options->target);
    bool macos = ir_target_is_macos(options->target);
    Arena arena = {0};
    Linker linker;
    PeLinker pe;
    LinkInputs inputs = {options, &arena, windows ? NULL : &linker, windows ? &pe : NULL, {0}};
    char *image = NULL;
    size_t length = 0;
    const char *entry = options->entry ? options->entry : pe32 ? "_start" : windows ? "start" : macos ? "_main" :
                        options->target == IR_TARGET_X86_64_OPENBSD ? "__start" : "_start";
    const char *output = options->output ? options->output
                       : windows ? (options->shared ? "a.dll" : "a.exe")
                       : options->shared ? (macos ? "a.dylib" : "a.so") : "a.out";
    int index, status = 1;

    if (windows) {
        pe_linker_init(&pe, &arena, options->target);
        if (options->standalone && !add_windows_start(&inputs)) goto cleanup;
    } else {
        linker_init(&linker, &arena, options->target);
        if (options->standalone && !macos) linker_add_start(&linker, entry);
    }
    for (index = 0; index < options->input_count; index++) {
        Input input = options->inputs[index];
        InputFile file = input.library ? find_library(options, &arena, input.name, false) : open_input(input.name);
        if (!file.path) {
            fprintf(stderr, "error: cannot find -l%s in the -L search directories\n", input.name);
            break;
        }
        if (!load_link_input(&inputs, file, false, 0)) break;
    }
    if (index == options->input_count) {
        const char *error;
        if (windows)
            error = options->shared ? pe_linker_layout_shared(&pe, input_basename(output), options->entry,
                                                              &image, &length)
                                    : pe_linker_layout(&pe, entry, &image, &length);
        else if (macos)
            error = options->shared ? macho_linker_layout_shared(&linker, input_basename(output), &image, &length)
                                    : macho_linker_layout(&linker, entry, &image, &length);
        else
            error = linker_layout(&linker, options->shared ? NULL : entry, &image, &length);
        if (error) fprintf(stderr, "link error: %s\n", error);
        else status = !write_link_output(output, image, length, options->shared);
    }
cleanup:
    free(image);
    if (windows) pe_linker_free(&pe);
    else linker_free(&linker);
    for (uint32_t item = 0; item < inputs.archives.length; item++) free(inputs.archives.data[item]);
    arena_free(&arena);
    return status;
}

static int run(const Options *options) {
    bool succeeded;
    const char *path;
    char *source, *text = NULL;
    size_t source_length = 0, output_length = 0;

    if (options->link) return link_inputs(options);
    if (options->archive) return archive_inputs(options);
#ifdef _WIN32
    /* A text-mode pipe would insert CR before every 0x0a in the object. */
    if (options->object && !options->output && _setmode(_fileno(stdout), _O_BINARY) == -1) {
        fprintf(stderr, "error: cannot set binary output mode\n");
        return 1;
    }
#endif
    path = options->inputs[0].name;
    source = read_input(path, &source_length);
    if (!source) return 1;
    succeeded = compile_input(options, path, source, source_length, &text, &output_length);
    free(source);
    if (succeeded && text) succeeded = write_output(options->output, text, output_length);
    free(text);
    return !succeeded;
}

int main(int argc, char **argv) {
    Arena arena = {0};
    Options options;
    int status;

    if (argc == 2 && !strcmp(argv[1], "--list-targets")) {
        const char *name;
        int index;
        for (index = 0; (name = ir_target_name((IrTarget)index)); index++) puts(name);
        return 0;
    }
    if (parse_options(argc, argv, &options, &arena)) {
        status = run(&options);
    } else {
        fprintf(stderr,
                "usage: %s --list-targets\n"
                "       %s [-o out.s] [--target target]\n"
                "       [-O0 | -O1] [--print | --check | --object] input.ir\n"
                "       %s --link [--target target] [-o output]\n"
                "       [--shared | --standalone] [--entry symbol] [--sysroot dir] [-L dir] input.ir/input.o/library/-l name ...\n"
                "       %s --archive [--target target] [-o library] input.ir/input.o ...\n"
                "       --entry with --shared sets a Windows DLL entry point\n"
                "       --tls-model=general-dynamic selects General Dynamic TLS on x86-64 ELF, AArch64 Linux and RV64 Linux\n",
                argv[0], argv[0], argv[0], argv[0]);
        status = 2;
    }
    arena_free(&arena);
    return status;
}
