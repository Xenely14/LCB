/* Load an ELF library through glibc and exercise relocations, function
 * pointers, constructors, destructors and symbol resolvers. */
#include "elf_test.h"

#if X64_LINUX
#include <dlfcn.h>

static int check(int condition, const char *what) {
    if (!condition) printf("shared_test: FAIL: %s\n", what);
    return condition;
}

static int add_assembly_fixture(Linker *linker, const char *name) {
    const char *compiler = getenv("CC");
    char command[512], path[128];
    char *object;
    size_t length;
    snprintf(path, sizeof path, "build/run/shared_%s.o", name);
    snprintf(command, sizeof command, "%s -c tests/shared/%s.s -o %s", compiler ? compiler : "cc", name, path);
    if (!check(system(command) == 0, "cannot assemble shared library fixture")) return 0;
    object = read_input(path, &length);
    if (!check(object != NULL, "cannot read shared library fixture")) return 0;
    linker_add_object(linker, name, object, length);
    free(object);
    return check(linker->error == NULL, linker->error);
}

static int run_shared_test(void) {
    char *object; size_t object_length;
    Arena arena = {0};
    Linker linker;
    int ok = 1;
    void *handle;
    int (*square)(int);
    int (**table)(int);
    int *counter;
    int **fini_observer, finalized = 0;

    object = compile_object("tests/shared/libtest.ir", IR_TARGET_X86_64_LINUX, &object_length);
    if (!object) return 0;

    linker_init(&linker, &arena, IR_TARGET_X86_64_LINUX);
    linker_add_object(&linker, "libtest.o", object, object_length);
    ok &= check(linker.error == NULL, linker.error);
    if (ok) ok = add_assembly_fixture(&linker, "startup");
#ifdef __GLIBC__
    if (ok) ok = add_assembly_fixture(&linker, "ifunc");
#endif

    if (ok) ok = write_elf(&linker, "build/run/shared_test.so", NULL);
    free(object);
    linker_free(&linker);
    arena_free(&arena);
    if (!ok) return 0;

    /* The real test: load it with the system's own dynamic linker. A
     * relative path works because it contains a '/' (dlopen(3): a filename
     * with a slash, relative or absolute, is used as given, never searched
     * for; only a bare name without one goes through the usual search). */
    handle = dlopen("build/run/shared_test.so", RTLD_NOW);
    ok &= check(handle != NULL, dlerror());
    if (!ok) return 0;

    /* POSIX requires void* -> function-pointer to round-trip through dlsym,
     * but ISO C forbids a direct cast between the two; writing through a
     * void** reinterpretation of &square (the idiom dlopen(3)'s own man
     * page uses) gets the same result without that -- an ordinary object
     * pointer conversion, which -Wpedantic has nothing to say about. */
    *(void **)&square = dlsym(handle, "lib_square");
    ok &= check(square != NULL, "dlsym(lib_square)");
    ok &= check(!square || square(7) == 49, "lib_square(7) != 49");

    table = (int (**)(int))dlsym(handle, "lib_table");
    ok &= check(table != NULL, "dlsym(lib_table)");
    /* table[0] is $lib_double, never exported itself -- only reachable
     * through this relocated pointer -- and table[1] is $lib_square again,
     * this time through the table rather than dlsym, so both the
     * local-symbol and the global-symbol RELATIVE-fixup paths get
     * exercised. */
    ok &= check(!table || table[0](5) == 10, "lib_table[0](5) != 10 (local-symbol pointer)");
    ok &= check(!table || table[1](5) == 25, "lib_table[1](5) != 25 (global-symbol pointer)");

    counter = (int *)dlsym(handle, "lib_counter");
    ok &= check(counter != NULL, "dlsym(lib_counter)");
    ok &= check(!counter || *counter == 42, "lib_counter != 42");

#ifdef __GLIBC__
    *(void **)&square = dlsym(handle, "lib_ifunc");
    table = (int (**)(int))dlsym(handle, "lib_ifunc_table");
    ok &= check(square && square(7) == 49, "IFUNC export did not select lib_square");
    ok &= check(table && table[0] && table[1] && table[0](7) == 49 && table[1](7) == 49,
                "IFUNC pointer initializers did not select lib_square");
#endif
    ok &= check(!dlsym(handle, "lib_initial"), "hidden reference exported its definition");
    counter = dlsym(handle, "lib_startup_state");
    ok &= check(counter && *counter == 21, "shared constructors did not run in priority order");
    fini_observer = dlsym(handle, "lib_fini_observer");
    if (fini_observer) *fini_observer = &finalized;
    ok &= check(dlclose(handle) == 0, "dlclose failed");
    ok &= check(finalized == 3, "shared destructor did not run during dlclose");
    return ok;
}
#endif /* X64_LINUX */

int main(void) {
#if X64_LINUX
    int ok = run_shared_test();
    printf("shared_test: %s\n", ok ? "ok" : "FAILED");
    return !ok;
#else
    printf("shared_test: skipped, needs an x86-64 Linux host\n");
    return 0;
#endif
}
