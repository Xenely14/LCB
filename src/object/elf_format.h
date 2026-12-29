#ifndef ELF_FORMAT_H
#define ELF_FORMAT_H

#include "bytes.h"

enum { ET_REL = 1, ET_EXEC = 2, ET_DYN = 3 };
enum {
    STB_LOCAL = 0, STB_GLOBAL = 1, STB_WEAK = 2,
    STT_NOTYPE = 0, STT_OBJECT = 1, STT_FUNC = 2, STT_SECTION = 3, STT_TLS = 6, STT_GNU_IFUNC = 10,
    STV_DEFAULT = 0, STV_INTERNAL = 1, STV_HIDDEN = 2, STV_PROTECTED = 3
};

enum {
    DT_NULL = 0, DT_NEEDED = 1, DT_PLTRELSZ = 2, DT_PLTGOT = 3, DT_HASH = 4,
    DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8, DT_RELAENT = 9,
    DT_STRSZ = 10, DT_SYMENT = 11, DT_INIT = 12, DT_FINI = 13, DT_SONAME = 14,
    DT_SYMBOLIC = 16, DT_REL = 17, DT_RELSZ = 18, DT_RELENT = 19, DT_PLTREL = 20,
    DT_JMPREL = 23, DT_BIND_NOW = 24, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26,
    DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28, DT_FLAGS = 30,
    DT_PREINIT_ARRAY = 32, DT_PREINIT_ARRAYSZ = 33, DT_GNU_HASH = 0x6ffffef5, DT_FLAGS_1 = 0x6ffffffb
};
enum { DF_SYMBOLIC = 2, DF_BIND_NOW = 8, DF_STATIC_TLS = 16, DF_1_NOW = 1 };

enum {
    SHT_PROGBITS = 1, SHT_SYMTAB = 2, SHT_STRTAB = 3, SHT_RELA = 4,
    SHT_HASH = 5, SHT_DYNAMIC = 6, SHT_NOTE = 7, SHT_NOBITS = 8, SHT_REL = 9, SHT_DYNSYM = 11,
    SHT_INIT_ARRAY = 14, SHT_FINI_ARRAY = 15, SHT_PREINIT_ARRAY = 16, SHT_GROUP = 17,
    SHT_X86_64_UNWIND = 0x70000001,
    SHF_WRITE = 1, SHF_ALLOC = 2, SHF_EXECINSTR = 4, SHF_INFO_LINK = 0x40, SHF_TLS = 0x400,
    SHN_UNDEF = 0, SHN_LORESERVE = 0xff00, SHN_ABS = 0xfff1, SHN_COMMON = 0xfff2, SHN_XINDEX = 0xffff
};

enum { EF_RISCV_RVC = 1, EF_RISCV_FLOAT_ABI_DOUBLE = 4 };
typedef enum {
    ELF_OSABI_SYSTEM_V = 0, ELF_OSABI_NETBSD = 2, ELF_OSABI_GNU = 3,
    ELF_OSABI_FREEBSD = 9, ELF_OSABI_OPENBSD = 12
} ElfOsAbi;

typedef enum {
    ELF_MACHINE_386 = 3,
    ELF_MACHINE_X86_64 = 62,
    ELF_MACHINE_ARM64 = 183,
    ELF_MACHINE_RISCV = 243
} ElfMachine;

static inline ElfMachine elf_machine(IrTarget target) {
    switch (target) {
    case IR_TARGET_X86_32_LINUX: return ELF_MACHINE_386;
    case IR_TARGET_AARCH64_LINUX: return ELF_MACHINE_ARM64;
    case IR_TARGET_RISCV64_LINUX: return ELF_MACHINE_RISCV;
    default: return ELF_MACHINE_X86_64;
    }
}

static inline ElfOsAbi elf_osabi(IrTarget target) {
    switch (target) {
    case IR_TARGET_X86_64_FREEBSD: return ELF_OSABI_FREEBSD;
    case IR_TARGET_X86_64_NETBSD: return ELF_OSABI_NETBSD;
    case IR_TARGET_X86_64_OPENBSD: return ELF_OSABI_OPENBSD;
    default: return ELF_OSABI_SYSTEM_V;
    }
}

enum {
    PT_LOAD = 1, PT_DYNAMIC = 2, PT_INTERP = 3, PT_NOTE = 4, PT_PHDR = 6, PT_TLS = 7,
    PT_GNU_STACK = 0x6474e551,
    PT_OPENBSD_MUTABLE = 0x65a3dbe5, PT_OPENBSD_RANDOMIZE = 0x65a3dbe6,
    PT_OPENBSD_SYSCALLS = 0x65a3dbe9
};

typedef struct {
    uint32_t name;
    uint16_t section;
    uint8_t binding, type, visibility;
    uint64_t value, size;
} ElfSymbol;

static inline unsigned elf_symbol_size(bool elf32) { return elf32 ? 16 : 24; }
static inline unsigned elf_reloc_size(bool elf32) { return elf32 ? 8 : 24; }

/* ELF32 puts value and size before the attributes, ELF64 puts them after. */
static inline ElfSymbol elf_read_symbol(const char *bytes, bool elf32) {
    const uint8_t *attributes = (const uint8_t *)bytes + (elf32 ? 12 : 4);
    return (ElfSymbol){
        .name = read_u32(bytes), .section = read_u16(attributes + 2),
        .binding = attributes[0] >> 4, .type = attributes[0] & 15, .visibility = attributes[1] & 3,
        .value = elf32 ? read_u32(bytes + 4) : read_u64(bytes + 8),
        .size = elf32 ? read_u32(bytes + 8) : read_u64(bytes + 16)
    };
}

void elf_write_symbol(char *bytes, const ElfSymbol *symbol, bool elf32);

typedef struct {
    uint32_t name, type, link, info;
    uint64_t flags, address, offset, size, alignment, entry_size;
} ElfSectionHeader;

static inline unsigned elf_header_size(bool elf32) { return elf32 ? 52 : 64; }
static inline unsigned elf_program_header_size(bool elf32) { return elf32 ? 32 : 56; }
static inline unsigned elf_section_header_size(bool elf32) { return elf32 ? 40 : 64; }

void elf_write_header(char *bytes, ElfMachine machine, ElfOsAbi osabi, uint16_t type, uint32_t flags);
void elf_set_sections(Buffer *image, bool elf32, uint16_t count);
void elf_write_section_header(char *bytes, const ElfSectionHeader *section, bool elf32);

#endif
