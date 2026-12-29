/* Links and runs an x86-64 Linux program against the system glibc. It checks
 * a PLT call, a GOT import of stderr and a direct reference to environ. */
#include "elf_test.h"

#if X64_LINUX
static bool run_dynlink_test(void) {
    static const char *const names[] = {"crt1.o", "crti.o", "crtn.o", "libc.so.6", NULL};
    const char *compiler = getenv("CC");
    char command[2 * PATH_LIMIT];
    Arena arena = {0};
    Linker linker;
    size_t hello_length, copy_length;

    snprintf(command, sizeof command, "%s -c tests/dynlink/environ.s -o build/run/environ.o",
             compiler ? compiler : "cc");
    if (system(command)) return false;
    char *hello = compile_object("tests/dynlink/hello.ir", IR_TARGET_X86_64_LINUX, &hello_length);
    char *copy = read_input("build/run/environ.o", &copy_length);
    RuntimeFile *runtime = load_runtime(names);
    bool ok = hello && copy && runtime;
    if (ok) {
        linker_init(&linker, &arena, IR_TARGET_X86_64_LINUX);
        linker_add_object(&linker, "hello.o", hello, hello_length);
        linker_add_object(&linker, "environ.o", copy, copy_length);
        ok = write_elf(&linker, "build/run/dynlink_test", runtime);
        linker_free(&linker);
    }
    free_runtime(runtime);
    free(copy);
    free(hello);
    arena_free(&arena);
    /* Only stderr passes through the GOT slot this test exercises. */
    return ok && check_output("build/run/dynlink_test 2>&1 1>/dev/null", "dynlink ok\n");
}
#endif

int main(void) {
#if X64_LINUX
    int ok = run_dynlink_test();
    printf("dynlink_test: %s\n", ok ? "ok" : "FAILED");
    return !ok;
#else
    printf("dynlink_test: skipped, needs an x86-64 Linux host\n");
    return 0;
#endif
}
