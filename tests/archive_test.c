/* Archive resolution runs on every host. Native Linux also links
 * the archive with the target C runtime and executes the result. */
#include "elf_test.h"
#include "../src/link/pelink.h"

static int check(int condition, const char *what) {
    if (!condition) printf("archive_test: FAIL: %s\n", what);
    return condition;
}

static int check_pe_import_order(void) {
    static const char first[] = "\0\0\xff\xff\0\0\x64\x86\0\0\0\0\x11\0\0\0\0\0\x04\0choice\0first.dll";
    static const char other[] = "\0\0\xff\xff\0\0\x64\x86\0\0\0\0\x11\0\0\0\0\0\x04\0choice\0other.dll";
    static const char source[] = "extern import fn i32 $choice()\nexport fn i32 $entry() {\n@entry:\n"
                                 "  %value = call i32 $choice()\n  ret %value\n}\n";
    const ArchiveMember members[] = {{"one", first, sizeof first}, {"two", other, sizeof other}};
    const IrTarget target = IR_TARGET_X86_64_WINDOWS;
    char *library = NULL, *later_library = NULL, *object = NULL;
    size_t library_size, later_size, object_size = 0;
    Arena arena = {0};
    PeLinker linker;
    IrError error = {0};
    IrModule *module = ir_parse(source, sizeof source - 1, &error);
    int ok = 0;

    pe_linker_init(&linker, &arena, target);
    if (module && ir_verify(module, &error)) object = ir_compile_object(module, target, &object_size, &error);
    if (object && !ar_write(target, members, 2, &library, &library_size) &&
        !ar_write(target, members + 1, 1, &later_library, &later_size)) {
        pe_linker_add_object(&linker, "entry.obj", object, object_size);
        pe_linker_add_archive(&linker, "first.lib", library, library_size);
        pe_linker_add_archive(&linker, "later.lib", later_library, later_size);
        pe_linker_resolve(&linker);
        ok = !linker.error && linker.imports.length == 1 &&
             !strcmp(linker.imports.data[0].record.dll_name, "first.dll");
    }
    pe_linker_free(&linker);
    arena_free(&arena);
    ir_module_free(module);
    free(object);
    free(library);
    free(later_library);
    return check(ok, "the first PE import record should win within and across archives");
}

/* Only slot requests the library. Verify the definitions that accompany it
 * in both orders, and keep the first of two weak definitions. */
static int check_common(IrTarget target) {
    const uint32_t weak = OBJ_SYMBOL_GLOBAL | OBJ_SYMBOL_WEAK;
    ObjSymbol request[] = {
        {"slot", OBJ_SYMBOL_GLOBAL, OBJ_UNDEF, 0, 0},
        {"first", weak, OBJ_ABS, 9, 0},
        {"early", weak, OBJ_ABS, 1, 0},
        {"late", OBJ_SYMBOL_GLOBAL, OBJ_COMMON, 8, 8}
    };
    ObjSymbol provide[] = {
        {"slot", OBJ_SYMBOL_GLOBAL, OBJ_COMMON, 32, 4},
        {"first", weak, OBJ_ABS, 27, 0},
        {"early", OBJ_SYMBOL_GLOBAL, OBJ_COMMON, 4, 4},
        {"late", weak, OBJ_ABS, 2, 0}
    };
    Arena arena = {0};
    Object object = {.arena = &arena};
    Linker linker;
    size_t input_size = 0, member_size = 0, library_size;
    char *library = NULL;
    int ok = 0;

    bool macho = ir_target_is_macos(target);
    if (!macho) {
        request[0].flags |= OBJ_SYMBOL_HIDDEN;
        provide[1].flags |= OBJ_SYMBOL_PROTECTED;
    }
    linker_init(&linker, &arena, target);
    object.symbols.data = request;
    object.symbols.length = sizeof request / sizeof *request;
    char *input = object_write(&object, target, &input_size);
    object.symbols.data = provide;
    object.symbols.length = sizeof provide / sizeof *provide;
    char *bytes = object_write(&object, target, &member_size);
    ArchiveMember member = {"slot.o", bytes, member_size};
    if (input && bytes && !ar_write(target, &member, 1, &library, &library_size)) {
        linker_add_object(&linker, "request.o", input, input_size);
        linker_add_archive(&linker, "libslot.a", library, library_size);
        linker_resolve(&linker);
        const GlobalSymbol *slot = linker_lookup(&linker, "slot");
        const GlobalSymbol *first = linker_lookup(&linker, "first");
        const GlobalSymbol *early = linker_lookup(&linker, "early");
        const GlobalSymbol *late = linker_lookup(&linker, "late");
        ok = !linker.error && slot && slot->kind == GSYM_COMMON && slot->storage_size == 4 &&
             slot->storage_align == 32 && first && first->weak && first->object_index == 0 &&
             (macho || (slot->hidden && first->protected_definition)) &&
             early && late && early->kind == (macho ? GSYM_DEFINED : GSYM_COMMON) &&
             late->kind == early->kind && early->weak == macho && late->weak == macho;
    }
    linker_free(&linker);
    arena_free(&arena);
    free(input);
    free(bytes);
    free(library);
    return check(ok, ir_target_is_macos(target) ? "Mach-O common symbols" : "ELF common symbols");
}

#ifdef __linux__
static int square_index_points_to_member(const char *data, size_t length, const char *header_name) {
    const unsigned char *index;
    uint32_t offset;
    if (length < 76 + sizeof "lib_square" || memcmp(data + 8, "/ ", 2)) return 0;
    index = (const unsigned char *)data + 68;
    if (memcmp(index, "\0\0\0\1", 4) || memcmp(index + 8, "lib_square", sizeof "lib_square")) return 0;
    offset = (uint32_t)index[4] << 24 | (uint32_t)index[5] << 16 | (uint32_t)index[6] << 8 | index[7];
    return offset <= length && length - offset >= 60 &&
           !memcmp(data + offset, header_name, strlen(header_name));
}

static int run_archive_test(IrTarget target) {
    char *libmath_o, *armain_o;
    size_t libmath_len, armain_len;
    ArchiveMember member, long_member;
    char *archive_bytes, *long_bytes;
    size_t archive_length, long_length;
    Archive reread, long_reread;
    Arena reread_arena = {0}, long_arena = {0}, arena = {0};
    Linker linker;
    RuntimeFile *runtime = NULL;
    const char *err;
    int ok = 1;

    libmath_o = compile_object("tests/archive/libmath.ir", target, &libmath_len);
    armain_o = compile_object("tests/archive/armain.ir", target, &armain_len);
    if (!libmath_o || !armain_o) { free(libmath_o); free(armain_o); return 0; }

    /* bundle, no linking performed */
    member.name = "libmath.o";
    member.data = libmath_o;
    member.length = libmath_len;
    err = ar_write(target, &member, 1, &archive_bytes, &archive_length);
    if (err) { free(libmath_o); free(armain_o); return check(0, err); }
    ok &= check(square_index_points_to_member(archive_bytes, archive_length, "libmath.o/"),
                "the symbol index did not point to the short-name member");

    /* round trip through ar_read */
    archive_init(&reread, &reread_arena);
    err = ar_read(&reread, archive_bytes, archive_length);
    ok &= check(err == NULL, "ar_read failed on what ar_write just wrote");
    ok &= check(!err && reread.members.length == 1, "expected exactly one member back");
    ok &= check(!err && reread.members.length == 1 && !strcmp(reread.members.data[0].name, "libmath.o"),
                "member name did not round-trip");
    ok &= check(!err && reread.members.length == 1 && reread.members.data[0].length == libmath_len &&
                    !memcmp(reread.members.data[0].data, libmath_o, libmath_len),
                "member bytes did not round-trip");

    /* a long (>15 byte) name goes through the "//" long-name table */
    long_member.name = "a-rather-long-archive-member-name.o";
    long_member.data = libmath_o;
    long_member.length = libmath_len;
    err = ar_write(target, &long_member, 1, &long_bytes, &long_length);
    if (err) {
        free(archive_bytes);
        free(libmath_o);
        free(armain_o);
        arena_free(&reread_arena);
        return check(0, err);
    }
    ok &= check(square_index_points_to_member(long_bytes, long_length, "/0 "),
                "the symbol index did not point past the long-name table");
    archive_init(&long_reread, &long_arena);
    err = ar_read(&long_reread, long_bytes, long_length);
    ok &= check(!err && long_reread.members.length == 1 &&
                    !strcmp(long_reread.members.data[0].name, long_member.name) &&
                    long_reread.members.data[0].length == libmath_len &&
                    !memcmp(long_reread.members.data[0].data, libmath_o, libmath_len),
                "long member name did not round-trip through the \"//\" table");
    free(long_bytes);
    arena_free(&long_arena);

    linker_init(&linker, &arena, target);
    linker_add_object(&linker, "armain.o", armain_o, armain_len);
    linker_add_archive(&linker, "libmath.a", archive_bytes, archive_length);
    if (ok) {
        runtime = load_runtime(runtime_names(target));
        ok = runtime && write_elf(&linker, "build/run/archive_test", runtime) &&
             check_output("build/run/archive_test", "49\n");
    }

    linker_free(&linker);
    free_runtime(runtime);
    free(libmath_o);
    free(armain_o);
    free(archive_bytes);
    arena_free(&arena);
    arena_free(&reread_arena);
    return ok;
}
#endif

int main(void) {
    int ok = check_pe_import_order();
    ok &= check_common(IR_TARGET_X86_64_LINUX);
    ok &= check_common(IR_TARGET_X86_64_MACOS);
#ifdef __linux__
    IrTarget target = ir_host_target();
    if (runtime_names(target)) ok &= run_archive_test(target);
    else printf("archive_test: skipped ELF execution, unsupported architecture\n");
#else
    printf("archive_test: skipped ELF execution, needs a Linux host\n");
#endif
    printf("archive_test: %s\n", ok ? "ok" : "FAILED");
    return !ok;
}
