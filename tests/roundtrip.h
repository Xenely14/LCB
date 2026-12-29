/* The properties shared by the tests and the fuzzer: whatever the verifier accepts
 * prints as text that is accepted again and printed the same way, and the code
 * generator either translates it or reports an error. */
#ifndef ROUNDTRIP_H
#define ROUNDTRIP_H

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/backend.h"

/* What the optimizer makes of a valid module is a valid module. */
static void check_optimized(const IrModule *module, const char *source, size_t length) {
    IrError error = {0};
    size_t text_length = 0;
    char *text = ir_print(module, &text_length);
    IrModule *again = ir_parse(text, text_length, &error);
    if (!again || !ir_verify(again, &error)) {
        fprintf(stderr, "optimized module is invalid: %s\n--- input\n%.*s\n--- optimized\n%s\n",
                error.message, (int)length, source, text);
        abort();
    }
    ir_module_free(again);
    free(text);
}

static void check_compilation(const char *source, size_t length, IrTarget target,
                              bool optimize, bool object) {
    IrError error;
    IrModule *module = ir_parse(source, length, &error);
    size_t output_length;
    char *output;

    if (!module || !ir_verify(module, &error)) {
        ir_module_free(module);
        return;
    }
    if (optimize) {
        /* Exercise target-independent optimization on the native object path. */
        if (!(object ? ir_optimize(module, &error) : ir_optimize_for_target(module, target, &error))) {
            if (!error.message[0]) {
                fprintf(stderr, "optimization failed without a message\n%.*s\n", (int)length, source);
                abort();
            }
            ir_module_free(module);
            return;
        }
        check_optimized(module, source, length);
    }
    output = object ? ir_compile_object(module, target, &output_length, &error)
                    : ir_compile(module, target, &output_length, &error);
    if (!output && !error.message[0]) {
        fprintf(stderr, "compilation failed without a message\n%.*s\n", (int)length, source);
        abort();
    }
    free(output);
    ir_module_free(module);
}

static void compile_if_valid(const char *source, size_t length) {
    static const IrTarget text_targets[] = {IR_TARGET_X86_64_LINUX, IR_TARGET_X86_64_WINDOWS,
        IR_TARGET_AARCH64_LINUX, IR_TARGET_RISCV64_LINUX, IR_TARGET_X86_32_LINUX,
        IR_TARGET_X86_64_MACOS, IR_TARGET_X86_32_WINDOWS};
    static const IrTarget object_targets[] = {IR_TARGET_X86_64_LINUX, IR_TARGET_X86_64_WINDOWS,
        IR_TARGET_AARCH64_LINUX, IR_TARGET_RISCV64_LINUX, IR_TARGET_X86_32_LINUX, IR_TARGET_X86_64_MACOS,
        IR_TARGET_X86_32_WINDOWS, IR_TARGET_X86_64_OPENBSD};
    size_t index;
    int optimize;

    for (optimize = 0; optimize < 2; optimize++) {
        for (index = 0; index < sizeof text_targets / sizeof *text_targets; index++)
            check_compilation(source, length, text_targets[index], optimize != 0, false);
        for (index = 0; index < sizeof object_targets / sizeof *object_targets; index++)
            check_compilation(source, length, object_targets[index], optimize != 0, true);
    }
}

static char *print_if_valid(const char *source, size_t length, IrError *error,
                            size_t *output_length) {
    IrModule *module = ir_parse(source, length, error);
    char *text = NULL;
    if (module && ir_verify(module, error)) text = ir_print(module, output_length);
    ir_module_free(module);
    return text;
}

/* 0: the text is rejected (reason in error); 1: accepted and the property holds. */
static int roundtrip(const char *source, size_t length, IrError *error) {
    size_t first_length = 0, second_length = 0;
    char *first = print_if_valid(source, length, error, &first_length), *second;
    IrError again;
    if (!first) return 0;
    second = print_if_valid(first, first_length, &again, &second_length);
    if (!second || first_length != second_length || memcmp(first, second, first_length) != 0) {
        fprintf(stderr, "round trip failed: %s\n--- input\n%.*s\n--- printed\n%s\n",
                second ? "output differs" : again.message, (int)length, source, first);
        abort();
    }
    free(first);
    free(second);
    compile_if_valid(source, length);
    return 1;
}

#endif
