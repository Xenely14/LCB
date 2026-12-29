/* Public interface of the backend library. */
#ifndef BACKEND_H
#define BACKEND_H

#include <stddef.h>
#include <stdint.h>

/* An IR module: everything read from one file. */
typedef struct IrModule IrModule;

/* The first error found. column == 0 if the column is unknown. */
typedef struct {
    uint32_t line;
    uint32_t column;
    char message[256];
} IrError;

/* Parses IR text. Returns NULL on error.
 * The library calls abort() when memory runs out. */
IrModule *ir_parse(const char *source, size_t length, IrError *error);

/* Checks types and IR rules. Returns 1 if the module is valid. */
int ir_verify(IrModule *module, IrError *error);

/* Optimizes a verified module without assuming a target. Returns 0 and
 * sets *error if an `inline` function cannot be inlined. */
int ir_optimize(IrModule *module, IrError *error);

/* Prints a module back as IR text. Release the string with free(). */
char *ir_print(const IrModule *module, size_t *length);

typedef enum {
    IR_TARGET_X86_64_LINUX,
    IR_TARGET_X86_64_WINDOWS,
    IR_TARGET_AARCH64_LINUX,
    IR_TARGET_RISCV64_LINUX,
    IR_TARGET_X86_32_LINUX,
    IR_TARGET_X86_64_MACOS,
    IR_TARGET_X86_32_WINDOWS,
    IR_TARGET_X86_32_WINDOWS_GNU,
    IR_TARGET_X86_64_FREEBSD,
    IR_TARGET_AARCH64_MACOS,
    IR_TARGET_AARCH64_WINDOWS,
    IR_TARGET_X86_64_NETBSD,
    IR_TARGET_X86_64_OPENBSD
} IrTarget;

/* Optimizes a verified module for the given target, including simplification
 * that depends on the pointer width. Compile the result for that target. */
int ir_optimize_for_target(IrModule *module, IrTarget target, IrError *error);

/* Optimizes a module while preserving calls to interposable ELF exports. */
int ir_optimize_for_elf_shared(IrModule *module, IrTarget target, IrError *error);

/* Translates a verified module into assembly text for the target assembler.
 * Returns NULL if something is not supported yet. Release the string with free(). */
char *ir_compile(IrModule *module, IrTarget target, size_t *length, IrError *error);

/* Translates a verified module directly into a relocatable object file.
 * Supports ELF for Linux and BSD, PE/COFF for Windows, and Mach-O for
 * macOS on their respective targets.
 * Returns NULL with *error set for unsupported targets or inline asm.
 * The output length is optional. Release the bytes with free(). */
char *ir_compile_object(IrModule *module, IrTarget target, size_t *length, IrError *error);

/* Emits an x86-64 ELF object with Initial Exec TLS for shared-library linking. */
char *ir_compile_elf_shared_object(IrModule *module, size_t *length, IrError *error);

/* Emits x86-64 ELF assembly or a relocatable object using General Dynamic TLS. */
char *ir_compile_elf_dynamic_tls(IrModule *module, int object, size_t *length, IrError *error);

/* Emits position-independent AArch64 assembly with dynamic TLS descriptors. */
char *ir_compile_arm64_shared_assembly(IrModule *module, size_t *length, IrError *error);
char *ir_compile_arm64_shared_object(IrModule *module, size_t *length, IrError *error);

/* Emits position-independent RV64 code with General Dynamic TLS. */
char *ir_compile_riscv64_shared(IrModule *module, int object, size_t *length, IrError *error);

void ir_module_free(IrModule *module);

#endif
