/* Build main() = 6 * 7 directly with LCB. Only the final image is written.
 * The C builder and object writer feed the internal linkers in memory.
 * The result needs no C runtime. On Win64 main is the PE entry point. */
#include "build.h"
#include "files.h"
#include "link/pelink.h"

static char *compile(IrTarget target, size_t *length) {
    IrModule *module = ir_module_new();
    IrError error = {0};
    uint32_t symbol;
    char *object = NULL;
    const char *failure = ir_build_declare(module, "main", 4, IR_SYMBOL_FUNCTION,
                                           IR_SYMBOL_EXPORT, 1, &symbol);
    if (failure) {
        fprintf(stderr, "%s\n", failure);
        ir_module_free(module);
        return NULL;
    }

    IrFunction *fn = ir_build_function(module, symbol);
    fn->return_type = IR_I32;
    uint32_t entry = ir_build_block(module, fn, "entry");
    IrOperand left = ir_const_i64(module, 6);
    IrOperand right = ir_const_i64(module, 7);
    IrOperand product = ir_build_binary(module, fn, entry, IR_OP_MUL, IR_I32,
                                        left, right, IR_NONE, 2);
    ir_build_ret(module, fn, entry, product, 3);

    if (ir_verify(module, &error) && ir_optimize_for_target(module, target, &error))
        object = ir_compile_object(module, target, length, &error);
    if (!object) fprintf(stderr, "%s\n", error.message);
    ir_module_free(module);
    return object;
}

int main(int argc, char **argv) {
    IrTarget target;
    if (argc != 3 || !ir_parse_target(argv[1], &target) ||
        (target != IR_TARGET_X86_64_WINDOWS && target != IR_TARGET_X86_64_LINUX &&
         target != IR_TARGET_AARCH64_LINUX)) {
        fprintf(stderr, "usage: frontend x86_64-windows|x86_64-linux|aarch64-linux OUTPUT\n");
        return 2;
    }

    size_t object_size = 0, image_size = 0;
    char *object = compile(target, &object_size);
    if (!object) return 1;

    Arena arena = {0};
    char *image = NULL;
    const char *error;
    if (target == IR_TARGET_X86_64_WINDOWS) {
        PeLinker pe;
        pe_linker_init(&pe, &arena, target);
        pe_linker_add_object(&pe, "example", object, object_size);
        error = pe_linker_layout(&pe, "main", &image, &image_size);
        pe_linker_free(&pe);
    } else {
        Linker elf;
        linker_init(&elf, &arena, target);
        linker_add_start(&elf, "_start");
        linker_add_object(&elf, "example", object, object_size);
        error = linker_layout(&elf, "_start", &image, &image_size);
        linker_free(&elf);
    }
    if (error) fprintf(stderr, "%s\n", error);
    bool ok = !error && write_link_output(argv[2], image, image_size, false);
    free(image);
    free(object);
    arena_free(&arena);
    return ok ? 0 : 1;
}
