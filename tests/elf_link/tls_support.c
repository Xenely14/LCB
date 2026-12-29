#include <elf.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__aarch64__)
#define TLS_PREFIX 16
#elif defined(__riscv)
#define TLS_PREFIX 0
#else
#error "Unsupported target for this TLS fixture"
#endif

_Thread_local _Alignas(64) int host_tls = 71;
extern _Thread_local int ir_tls;
extern const unsigned char __ehdr_start[];
void set_test_tp(void *pointer);

static _Alignas(64) unsigned char thread_storage[256];

int prepare_tls(void) {
    const Elf64_Ehdr *header = (const Elf64_Ehdr *)__ehdr_start;
    const Elf64_Phdr *programs = (const Elf64_Phdr *)(__ehdr_start + header->e_phoff);
    uint16_t index;
    for (index = 0; index < header->e_phnum; index++) {
        const Elf64_Phdr *program = &programs[index];
        size_t alignment, offset, byte;
        volatile unsigned char *destination;
        const unsigned char *source;
        if (program->p_type != PT_TLS) continue;
        alignment = (size_t)program->p_align;
        if (!alignment || alignment > 64 || (alignment & (alignment - 1))) return 2;
        offset = (TLS_PREFIX + alignment - 1) & ~(alignment - 1);
        if (program->p_filesz > program->p_memsz || program->p_memsz > sizeof thread_storage - offset)
            return 3;
        destination = thread_storage + offset;
        source = (const unsigned char *)(uintptr_t)program->p_vaddr;
        for (byte = 0; byte < program->p_filesz; byte++) destination[byte] = source[byte];
        for (; byte < program->p_memsz; byte++) destination[byte] = 0;
        set_test_tp(thread_storage);
        return 0;
    }
    return 4;
}

int host_tls_step(int increment) {
    host_tls += increment;
    return host_tls + ir_tls;
}
