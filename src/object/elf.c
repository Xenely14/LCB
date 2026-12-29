/* Read and write ELF relocatable objects without host-specific ELF headers. */
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "elf_format.h"
#include "object.h"
#include "link/riscv64_link.h"

enum {
    GRP_COMDAT = 1,
    R_386_TLS_DESC_CALL = 40, R_X86_64_TLSDESC_CALL = 35,
    R_AARCH64_TLSDESC_LDR = 567, R_AARCH64_TLSDESC_CALL = 569,
    R_RISCV_TPREL_ADD = 32, R_RISCV_ALIGN = 43, R_RISCV_RELAX = 51
};

/* The linker accepts more ABI relocation types than the compiler emits.
 * Each kind has at most one output encoding per target. The two directions
 * are indexed once per object, outside the per-relocation loop. */
typedef struct {
    uint16_t type;
    uint8_t kind;
    bool emit;
} ElfReloc;

static const ElfReloc x86_64_relocs[] = {
    {1, OBJ_REL_ABS64, true},                        /* R_X86_64_64 */
    {2, OBJ_REL_PC32, true},                         /* R_X86_64_PC32 */
    {3, OBJ_REL_GOT_ENTRY32, false},                 /* R_X86_64_GOT32 */
    {4, OBJ_REL_PLT32, true},                        /* R_X86_64_PLT32 */
    {9, OBJ_REL_GOT32, true},                        /* R_X86_64_GOTPCREL */
    {10, OBJ_REL_ABS32, true},                       /* R_X86_64_32 */
    {11, OBJ_REL_ABS32_SIGNED, true},                /* R_X86_64_32S */
    {19, OBJ_REL_TLSGD, true},                       /* R_X86_64_TLSGD */
    {20, OBJ_REL_TLSLD, true},                       /* R_X86_64_TLSLD */
    {21, OBJ_REL_DTPOFF32, true},                    /* R_X86_64_DTPOFF32 */
    {22, OBJ_REL_GOTTPOFF, true},                    /* R_X86_64_GOTTPOFF */
    {23, OBJ_REL_TPOFF32, true},                     /* R_X86_64_TPOFF32 */
    {24, OBJ_REL_PC64, false},                       /* R_X86_64_PC64 */
    {25, OBJ_REL_GOTOFF64, false},                   /* R_X86_64_GOTOFF64 */
    {26, OBJ_REL_GOTPC32, false},                    /* R_X86_64_GOTPC32 */
    {27, OBJ_REL_GOT_ENTRY64, false},                /* R_X86_64_GOT64 */
    {28, OBJ_REL_GOT64, false},                      /* R_X86_64_GOTPCREL64 */
    {29, OBJ_REL_GOTPC64, false},                    /* R_X86_64_GOTPC64 */
    {31, OBJ_REL_PLTOFF64, false},                   /* R_X86_64_PLTOFF64 */
    {34, OBJ_REL_TLSDESC, true},                     /* R_X86_64_GOTPC32_TLSDESC */
    /* Relaxation is optional. Keep the GOT load for both variants. */
    {41, OBJ_REL_GOT32, false},                      /* R_X86_64_GOTPCRELX */
    {42, OBJ_REL_GOT32, false},                      /* R_X86_64_REX_GOTPCRELX */
    {0}
};

static const ElfReloc i386_relocs[] = {
    {1, OBJ_REL_ABS32, true},                        /* R_386_32 */
    {2, OBJ_REL_PC32, true},                         /* R_386_PC32 */
    {3, OBJ_REL_GOT_ENTRY32, true},                  /* R_386_GOT32 */
    {4, OBJ_REL_PLT32, true},                        /* R_386_PLT32 */
    {9, OBJ_REL_GOTOFF32, true},                     /* R_386_GOTOFF */
    {10, OBJ_REL_GOTPC32, true},                     /* R_386_GOTPC */
    {15, OBJ_REL_GOTTPOFF_ABS32, true},              /* R_386_TLS_IE */
    {16, OBJ_REL_GOTTPOFF, true},                    /* R_386_TLS_GOTIE */
    {17, OBJ_REL_TPOFF32, true},                     /* R_386_TLS_LE */
    {18, OBJ_REL_TLSGD32, true},                     /* R_386_TLS_GD */
    {19, OBJ_REL_TLSLD32, true},                     /* R_386_TLS_LDM */
    {32, OBJ_REL_DTPOFF32, true},                    /* R_386_TLS_LDO_32 */
    {33, OBJ_REL_GOT_NEGATED_TPOFF, true},           /* R_386_TLS_IE_32 */
    {34, OBJ_REL_NEGATED_TPOFF32, true},             /* R_386_TLS_LE_32 */
    {39, OBJ_REL_TLSDESC, true},                     /* R_386_TLS_GOTDESC */
    {43, OBJ_REL_GOT_ENTRY32, false},                /* R_386_GOT32X */
    {0}
};

static const ElfReloc arm64_relocs[] = {
    {257, OBJ_REL_ABS64, true},                      /* R_AARCH64_ABS64 */
    {258, OBJ_REL_ABS32, false},                     /* R_AARCH64_ABS32 */
    {259, OBJ_REL_ARM64_ABS16, false},               /* R_AARCH64_ABS16 */
    {260, OBJ_REL_ARM64_PREL64, false},              /* R_AARCH64_PREL64 */
    {261, OBJ_REL_PC32, false},                      /* R_AARCH64_PREL32 */
    {262, OBJ_REL_ARM64_PREL16, false},              /* R_AARCH64_PREL16 */
    {273, OBJ_REL_ARM64_BRANCH19, false},            /* R_AARCH64_LD_PREL_LO19 */
    {274, OBJ_REL_ARM64_ADR21, false},               /* R_AARCH64_ADR_PREL_LO21 */
    {275, OBJ_REL_ARM64_ADRP, true},                 /* R_AARCH64_ADR_PREL_PG_HI21 */
    {276, OBJ_REL_ARM64_ADRP_NC, false},             /* R_AARCH64_ADR_PREL_PG_HI21_NC */
    {277, OBJ_REL_ARM64_LO12, true},                 /* R_AARCH64_ADD_ABS_LO12_NC */
    {278, OBJ_REL_ARM64_LO12, false},                /* R_AARCH64_LDST8_ABS_LO12_NC */
    {279, OBJ_REL_ARM64_BRANCH14, false},            /* R_AARCH64_TSTBR14 */
    {280, OBJ_REL_ARM64_BRANCH19, false},            /* R_AARCH64_CONDBR19 */
    {282, OBJ_REL_ARM64_JUMP26, false},              /* R_AARCH64_JUMP26 */
    {283, OBJ_REL_ARM64_CALL26, true},               /* R_AARCH64_CALL26 */
    {284, OBJ_REL_ARM64_LO12_16, false},             /* R_AARCH64_LDST16_ABS_LO12_NC */
    {285, OBJ_REL_ARM64_LO12_32, false},             /* R_AARCH64_LDST32_ABS_LO12_NC */
    {286, OBJ_REL_ARM64_LO12_64, false},             /* R_AARCH64_LDST64_ABS_LO12_NC */
    {299, OBJ_REL_ARM64_LO12_128, false},            /* R_AARCH64_LDST128_ABS_LO12_NC */
    {311, OBJ_REL_ARM64_GOT_PAGE, true},             /* R_AARCH64_ADR_GOT_PAGE */
    {312, OBJ_REL_ARM64_GOT_LO12, true},             /* R_AARCH64_LD64_GOT_LO12_NC */
    {314, OBJ_REL_PC32, false},                      /* R_AARCH64_PLT32 */
    {541, OBJ_REL_ARM64_TLS_IE_PAGE, true},          /* R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21 */
    {542, OBJ_REL_ARM64_TLS_IE_LO12, true},          /* R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC */
    {543, OBJ_REL_ARM64_TLS_IE_LITERAL, false},      /* R_AARCH64_TLSIE_LD_GOTTPREL_PREL19 */
    {549, OBJ_REL_ARM64_TLS_LE_HI12, true},          /* R_AARCH64_TLSLE_ADD_TPREL_HI12 */
    {550, OBJ_REL_ARM64_TLS_LE_LO12, false},         /* R_AARCH64_TLSLE_ADD_TPREL_LO12 */
    {551, OBJ_REL_ARM64_TLS_LE_LO12_NC, true},       /* R_AARCH64_TLSLE_ADD_TPREL_LO12_NC */
    {560, OBJ_REL_ARM64_TLSDESC_LITERAL, false},     /* R_AARCH64_TLSDESC_LD_PREL19 */
    {561, OBJ_REL_ARM64_TLSDESC_ADR, false},         /* R_AARCH64_TLSDESC_ADR_PREL21 */
    {562, OBJ_REL_ARM64_TLSDESC_PAGE, true},         /* R_AARCH64_TLSDESC_ADR_PAGE21 */
    {563, OBJ_REL_ARM64_TLSDESC_LOAD, true},         /* R_AARCH64_TLSDESC_LD64_LO12 */
    {564, OBJ_REL_ARM64_TLSDESC_ADD, true},          /* R_AARCH64_TLSDESC_ADD_LO12 */
    {R_AARCH64_TLSDESC_CALL, OBJ_REL_ARM64_TLSDESC_CALL, true},
    {0}
};

static const ElfReloc riscv64_relocs[] = {
    {1, OBJ_REL_ABS32, false},                       /* R_RISCV_32 */
    {2, OBJ_REL_ABS64, true},                        /* R_RISCV_64 */
    {16, OBJ_REL_RISCV_BRANCH, false},               /* R_RISCV_BRANCH */
    {17, OBJ_REL_RISCV_JAL, false},                  /* R_RISCV_JAL */
    {18, OBJ_REL_RISCV_CALL, false},                 /* R_RISCV_CALL */
    {19, OBJ_REL_RISCV_CALL, true},                  /* R_RISCV_CALL_PLT */
    {20, OBJ_REL_RISCV_GOT_HI20, true},              /* R_RISCV_GOT_HI20 */
    {21, OBJ_REL_RISCV_TLS_GOT_HI20, true},          /* R_RISCV_TLS_GOT_HI20 */
    {22, OBJ_REL_RISCV_TLS_GD_HI20, true},           /* R_RISCV_TLS_GD_HI20 */
    {23, OBJ_REL_RISCV_PCREL_HI20, true},            /* R_RISCV_PCREL_HI20 */
    {24, OBJ_REL_RISCV_PCREL_LO12_I, true},          /* R_RISCV_PCREL_LO12_I */
    {25, OBJ_REL_RISCV_PCREL_LO12_S, false},         /* R_RISCV_PCREL_LO12_S */
    {26, OBJ_REL_RISCV_HI20, false},                 /* R_RISCV_HI20 */
    {27, OBJ_REL_RISCV_LO12_I, false},               /* R_RISCV_LO12_I */
    {28, OBJ_REL_RISCV_LO12_S, false},               /* R_RISCV_LO12_S */
    {29, OBJ_REL_RISCV_TPREL_HI20, true},            /* R_RISCV_TPREL_HI20 */
    {30, OBJ_REL_RISCV_TPREL_LO12_I, true},          /* R_RISCV_TPREL_LO12_I */
    {31, OBJ_REL_RISCV_TPREL_LO12_S, false},         /* R_RISCV_TPREL_LO12_S */
    {33, OBJ_REL_RISCV_ADD8, false},                 /* R_RISCV_ADD8 */
    {34, OBJ_REL_RISCV_ADD16, false},                /* R_RISCV_ADD16 */
    {35, OBJ_REL_RISCV_ADD32, false},                /* R_RISCV_ADD32 */
    {36, OBJ_REL_RISCV_ADD64, false},                /* R_RISCV_ADD64 */
    {37, OBJ_REL_RISCV_SUB8, false},                 /* R_RISCV_SUB8 */
    {38, OBJ_REL_RISCV_SUB16, false},                /* R_RISCV_SUB16 */
    {39, OBJ_REL_RISCV_SUB32, false},                /* R_RISCV_SUB32 */
    {40, OBJ_REL_RISCV_SUB64, false},                /* R_RISCV_SUB64 */
    {44, OBJ_REL_RISCV_RVC_BRANCH, false},           /* R_RISCV_RVC_BRANCH */
    {45, OBJ_REL_RISCV_RVC_JUMP, false},             /* R_RISCV_RVC_JUMP */
    {52, OBJ_REL_RISCV_SUB6, false},                 /* R_RISCV_SUB6 */
    {53, OBJ_REL_RISCV_SET6, false},                 /* R_RISCV_SET6 */
    {54, OBJ_REL_RISCV_SET8, false},                 /* R_RISCV_SET8 */
    {55, OBJ_REL_RISCV_SET16, false},                /* R_RISCV_SET16 */
    {56, OBJ_REL_RISCV_SET32, false},                /* R_RISCV_SET32 */
    {57, OBJ_REL_PC32, false},                       /* R_RISCV_32_PCREL */
    {60, OBJ_REL_RISCV_SET_ULEB128, false},          /* R_RISCV_SET_ULEB128 */
    {61, OBJ_REL_RISCV_SUB_ULEB128, false},          /* R_RISCV_SUB_ULEB128 */
    {0}
};

static const ElfReloc *relocations_for(ElfMachine machine) {
    switch (machine) {
    case ELF_MACHINE_386: return i386_relocs;
    case ELF_MACHINE_ARM64: return arm64_relocs;
    case ELF_MACHINE_RISCV: return riscv64_relocs;
    default: return x86_64_relocs;
    }
}

/* Both writers reserve a zeroed file header before placing any sections. */
void elf_write_header(char *bytes, ElfMachine machine, ElfOsAbi osabi, uint16_t type, uint32_t flags) {
    bool elf32 = machine == ELF_MACHINE_386;
    unsigned size = elf_header_size(elf32);
    memcpy(bytes, "\177ELF", 4);
    bytes[4] = elf32 ? 1 : 2;
    bytes[5] = bytes[6] = 1;
    bytes[7] = (char)(osabi == ELF_OSABI_NETBSD ? ELF_OSABI_SYSTEM_V : osabi);
    put_u16(bytes + 16, type);
    put_u16(bytes + 18, (uint16_t)machine);
    put_u32(bytes + 20, 1);
    put_u32(bytes + size - 16, flags);
    put_u16(bytes + size - 12, (uint16_t)size);
}

/* Both tables end with .shstrtab. Call just before appending the headers. */
void elf_set_sections(Buffer *image, bool elf32, uint16_t count) {
    char *fields = image->data + elf_header_size(elf32) - 6;
    unsigned width = elf32 ? 4 : 8;
    put_word(image->data + 24 + 2 * width, image->length, width);
    put_u16(fields, (uint16_t)elf_section_header_size(elf32));
    put_u16(fields + 2, count);
    put_u16(fields + 4, (uint16_t)(count - 1));
}

void elf_write_section_header(char *bytes, const ElfSectionHeader *section, bool elf32) {
    unsigned word = elf32 ? 4 : 8;
    unsigned link_offset = 8 + 4 * word;
    put_word(bytes, section->name, 4);
    put_word(bytes + 4, section->type, 4);
    put_word(bytes + 8, section->flags, word);
    put_word(bytes + 8 + word, section->address, word);
    put_word(bytes + 8 + 2 * word, section->offset, word);
    put_word(bytes + 8 + 3 * word, section->size, word);
    put_word(bytes + link_offset, section->link, 4);
    put_word(bytes + link_offset + 4, section->info, 4);
    put_word(bytes + link_offset + 8, section->alignment, word);
    put_word(bytes + link_offset + 8 + word, section->entry_size, word);
}

void elf_write_symbol(char *bytes, const ElfSymbol *symbol, bool elf32) {
    unsigned width = elf32 ? 4 : 8;
    uint8_t *attributes = (uint8_t *)bytes + (elf32 ? 12 : 4);
    put_u32(bytes, symbol->name);
    attributes[0] = (uint8_t)(symbol->binding << 4 | symbol->type);
    attributes[1] = symbol->visibility;
    put_u16(attributes + 2, symbol->section);
    put_word(bytes + width, symbol->value, width);
    put_word(bytes + 2 * width, symbol->size, width);
}

typedef struct {
    uint32_t index; /* symbol table index after ordering locals before globals */
    bool tls;       /* external TLS symbols can be identified only by their relocations */
} SymbolSlot;

static bool emit_symbols(const Object *object, Buffer *output, Buffer *strings, SymbolSlot *slots,
                         ElfSectionHeader *table, bool elf32) {
    unsigned width = elf_symbol_size(elf32);
    table->size = ((uint64_t)object->symbols.length + 1) * width;
    if ((size_t)table->size != table->size) return false;
    char *entries = buffer_extend(output, (size_t)table->size);
    memset(entries, 0, width); /* null symbol */
    uint32_t next = 1;
    for (unsigned pass = 0; pass < 2; pass++) {
        bool globals = pass == 1;
        if (globals) table->info = next; /* first global */
        for (uint32_t index = 0; index < object->symbols.length; index++) {
            const ObjSymbol *symbol = &object->symbols.data[index];
            bool external = symbol->section == OBJ_UNDEF;
            bool global = external || (symbol->flags & (OBJ_SYMBOL_GLOBAL | OBJ_SYMBOL_WEAK));
            if (global != globals) continue;
            ElfSymbol entry = {
                .name = strings_add(strings, symbol->name), .size = symbol->size,
                .value = external ? 0 : symbol->offset,
                .binding = symbol->flags & OBJ_SYMBOL_WEAK ? STB_WEAK : global ? STB_GLOBAL : STB_LOCAL,
                .visibility = symbol->flags & OBJ_SYMBOL_HIDDEN ? STV_HIDDEN :
                              symbol->flags & OBJ_SYMBOL_PROTECTED ? STV_PROTECTED : STV_DEFAULT
            };
            if (elf32 && (entry.value > UINT32_MAX || entry.size > UINT32_MAX)) return false;
            if (external) {
                entry.type = slots[index].tls ? STT_TLS : STT_NOTYPE;
            } else if (symbol->section == OBJ_ABS || symbol->section == OBJ_COMMON) {
                entry.section = symbol->section == OBJ_ABS ? SHN_ABS : SHN_COMMON;
                entry.type = STT_OBJECT;
            } else {
                entry.section = (uint16_t)(symbol->section + 1);
                if (symbol->flags & OBJ_SYMBOL_SECTION) entry.type = STT_SECTION;
                else if (object->sections.data[symbol->section].flags & OBJ_SECTION_TLS) entry.type = STT_TLS;
                else if (symbol->flags & OBJ_SYMBOL_IFUNC) entry.type = STT_GNU_IFUNC;
                else entry.type = symbol->flags & OBJ_SYMBOL_FUNCTION ? STT_FUNC : STT_OBJECT;
            }
            slots[index].index = next;
            elf_write_symbol(entries + (size_t)next * width, &entry, elf32);
            next++;
        }
    }
    return true;
}

/* Once the symbol slots are known, fill the space reserved before .symtab. */
static bool emit_relocations(const Object *object, char *bytes, const ElfSectionHeader *table,
                             const SymbolSlot *slots, ElfMachine machine) {
    uint16_t types[UINT8_MAX + 1] = {0};
    for (const ElfReloc *reloc = relocations_for(machine); reloc->type; reloc++)
        if (reloc->emit) types[reloc->kind] = reloc->type;
    bool elf32 = machine == ELF_MACHINE_386;
    for (uint32_t index = 0; index < object->sections.length; index++) {
        const ObjSection *section = &object->sections.data[index];
        if (!section->relocs.length) continue;
        char *destination = bytes + table->offset;
        for (uint32_t pos = 0; pos < section->relocs.length; pos++) {
            const ObjReloc *entry = &section->relocs.data[pos];
            uint32_t symbol = slots[entry->symbol].index, type = types[entry->kind];
            if (!type) return false;
            if (elf32) {
                put_u32(destination, entry->offset);
                put_u32(destination + 4, (symbol << 8) | type);
            } else {
                put_u64(destination, entry->offset);
                put_u64(destination + 8, ((uint64_t)symbol << 32) | type);
                put_u64(destination + 16, (uint64_t)entry->addend);
            }
            destination += table->entry_size;
        }
        table++;
    }
    return true;
}

char *elf_write(const Object *object, IrTarget target, size_t *length) {
    ElfMachine machine = elf_machine(target);
    bool elf32 = machine == ELF_MACHINE_386;
    unsigned word = elf32 ? 4 : 8;
    Buffer output = {0}, names = {0}, strings = {0};
    bool success = false;

    /* Null, user sections, .note.GNU-stack, relocations, then the three tables. */
    if (object->sections.length >= SHN_LORESERVE) return NULL;
    if (elf32 && object->symbols.length >= (1u << 24)) return NULL;
    uint32_t first_reloc = object->sections.length + 2, symtab = first_reloc;
    for (uint32_t index = 0; index < object->sections.length; index++)
        if (object->sections.data[index].relocs.length) symtab++;
    uint32_t strtab = symtab + 1, shstrtab = symtab + 2, count = shstrtab + 1;
    if (count >= SHN_LORESERVE) return NULL; /* no extended section numbering */
    ElfSectionHeader *sections = calloc(count, sizeof *sections);
    SymbolSlot *slots = calloc(object->symbols.length ? object->symbols.length : 1, sizeof *slots);
    if (!sections || !slots) abort();

    buffer_zero(&output, elf_header_size(elf32));
    elf_write_header(output.data, machine, elf_osabi(target), ET_REL,
                     machine == ELF_MACHINE_RISCV ? EF_RISCV_FLOAT_ABI_DOUBLE : 0);
    buffer_u8(&names, 0);
    buffer_u8(&strings, 0);
    for (uint32_t index = 0; index < object->sections.length; index++) {
        const ObjSection *user = &object->sections.data[index];
        ElfSectionHeader *section = &sections[index + 1];
        section->name = strings_add(&names, user->name);
        section->type = user->flags & OBJ_SECTION_NOBITS ? SHT_NOBITS : SHT_PROGBITS;
        section->flags = SHF_ALLOC | (user->flags & OBJ_SECTION_WRITE ? SHF_WRITE : 0) |
                         (user->flags & OBJ_SECTION_EXEC ? SHF_EXECINSTR : 0) |
                         (user->flags & OBJ_SECTION_TLS ? SHF_TLS : 0);
        section->alignment = user->align ? user->align : 1;
        buffer_align(&output, user->align);
        section->offset = output.length;
        section->size = section->type == SHT_NOBITS ? user->nobits_size : user->data.length;
        if (elf32 && (section->size > UINT32_MAX ||
                      (section->type != SHT_NOBITS && !bytes_fit(UINT32_MAX, output.length, section->size)))) goto done;
        if (section->type != SHT_NOBITS) buffer_put(&output, user->data.data, user->data.length);
        for (uint32_t pos = 0; pos < user->relocs.length; pos++) {
            const ObjReloc *reloc = &user->relocs.data[pos];
            if (needs_tls_symbol(reloc->kind)) slots[reloc->symbol].tls = true;
            if (elf32) { /* REL stores each addend at the relocation site. */
                if (section->type == SHT_NOBITS || !bytes_fit(user->data.length, reloc->offset, 4)) goto done;
                put_u32(output.data + section->offset + reloc->offset, (uint32_t)reloc->addend);
            }
        }
    }
    sections[first_reloc - 1] = (ElfSectionHeader){
        .name = strings_add(&names, ".note.GNU-stack"), .type = SHT_PROGBITS, .alignment = 1, .offset = output.length
    };

    buffer_align(&output, word);
    uint32_t cursor = first_reloc;
    for (uint32_t index = 0; index < object->sections.length; index++) {
        const ObjSection *user = &object->sections.data[index];
        if (!user->relocs.length) continue;
        ElfSectionHeader *section = &sections[cursor++];
        section->name = (uint32_t)names.length;
        buffer_string(&names, elf32 ? ".rel" : ".rela");
        if (user->name[0] != '.') buffer_u8(&names, '.');
        strings_add(&names, user->name);
        section->type = elf32 ? SHT_REL : SHT_RELA;
        section->info = index + 1;
        section->link = symtab;
        section->alignment = word;
        section->offset = output.length;
        section->entry_size = elf_reloc_size(elf32);
        section->size = user->relocs.length * section->entry_size;
        if ((size_t)section->size != section->size) goto done;
        buffer_extend(&output, (size_t)section->size);
    }

    sections[symtab] = (ElfSectionHeader){
        .name = strings_add(&names, ".symtab"), .type = SHT_SYMTAB, .link = strtab,
        .offset = output.length, .alignment = word, .entry_size = elf_symbol_size(elf32)
    };
    if (!emit_symbols(object, &output, &strings, slots, &sections[symtab], elf32)) goto done;
    if (first_reloc != symtab && !emit_relocations(object, output.data, &sections[first_reloc], slots, machine))
        goto done;

    sections[strtab] = (ElfSectionHeader){
        .name = strings_add(&names, ".strtab"), .type = SHT_STRTAB,
        .offset = output.length, .size = strings.length, .alignment = 1
    };
    buffer_put(&output, strings.data, strings.length);
    uint32_t name_offset = strings_add(&names, ".shstrtab");
    sections[shstrtab] = (ElfSectionHeader){
        .name = name_offset, .type = SHT_STRTAB, .offset = output.length, .size = names.length, .alignment = 1
    };
    buffer_put(&output, names.data, names.length);

    buffer_align(&output, word);
    unsigned width = elf_section_header_size(elf32);
    if (elf32 && (uint64_t)output.length + width * count > UINT32_MAX) goto done;
    elf_set_sections(&output, elf32, (uint16_t)count);
    char *headers = buffer_extend(&output, width * count);
    for (uint32_t index = 0; index < count; index++)
        elf_write_section_header(headers + index * width, &sections[index], elf32);
    success = true;

done:
    free(slots);
    free(sections);
    free(strings.data);
    free(names.data);
    if (!success) {
        free(output.data);
        return NULL;
    }
    if (length) *length = output.length;
    return output.data;
}

static const char *elf_string(const char *table, uint64_t size, uint32_t offset) {
    if (offset >= size || !memchr(table + offset, 0, (size_t)(size - offset))) return NULL;
    return table + offset;
}

/* Keep the unwind sections on targets whose startup objects register them.
 * Debug information and compiler metadata are omitted from the image. */
static bool is_dropped_section(const char *name, bool keep_unwind) {
    bool unwind = !strncmp(name, ".eh_frame", 9) || !strncmp(name, ".gcc_except_table", 17);
    return (!keep_unwind && unwind) || !strncmp(name, ".debug", 6) ||
          !strncmp(name, ".note", 5) || !strcmp(name, ".comment") ||
           !strcmp(name, ".gnu.attributes") || !strcmp(name, ".line");
}

static void add_version_alias(Object *object, ObjSymbol definition, const char *name) {
    size_t length = strlen(name);
    uint32_t found = map_get(&object->symbol_names, name, length);
    if (found) {
        const ObjSymbol *existing = &object->symbols.data[found - 1];
        if (existing->section == definition.section && existing->offset == definition.offset &&
            existing->flags == definition.flags) return;
    }
    definition.name = name;
    VECTOR_PUSH(object->arena, object->symbols, definition);
    if (!found) map_put(object->arena, &object->symbol_names, name, length, object->symbols.length);
}

static void add_default_versions(Object *object) {
    uint32_t index, count = object->symbols.length;
    for (index = 0; index < count; index++) {
        ObjSymbol definition = object->symbols.data[index];
        const char *version;
        size_t base_length, suffix_length;
        char *explicit_name;
        if (!(definition.flags & OBJ_SYMBOL_GLOBAL) || definition.section == OBJ_UNDEF) continue;
        version = strstr(definition.name, "@@");
        if (!version || version == definition.name || !version[2]) continue;
        base_length = (size_t)(version - definition.name);
        add_version_alias(object, definition, arena_strndup(object->arena, definition.name, base_length));
        /* An explicit reference uses a single @, even for the default version. */
        suffix_length = strlen(version + 2) + 1;
        explicit_name = arena_alloc(object->arena, base_length + 1 + suffix_length);
        memcpy(explicit_name, definition.name, base_length + 1);
        memcpy(explicit_name + base_length + 1, version + 2, suffix_length);
        add_version_alias(object, definition, explicit_name);
    }
}

const char *elf_read(Object *object, IrTarget platform, const char *data, size_t length, ObjectReadMode mode) {
    ElfMachine machine = elf_machine(platform);
    bool keep_unwind = machine == ELF_MACHINE_ARM64 || machine == ELF_MACHINE_RISCV ||
                       platform == IR_TARGET_X86_64_NETBSD || platform == IR_TARGET_X86_64_OPENBSD;
    bool elf32 = machine == ELF_MACHINE_386, arm64 = machine == ELF_MACHINE_ARM64;
    bool riscv64 = machine == ELF_MACHINE_RISCV;
    uint32_t header_size = elf_header_size(elf32), section_size = elf_section_header_size(elf32);
    uint32_t entry_size = elf_symbol_size(elf32), reloc_size = elf_reloc_size(elf32);
    uint32_t offset_field = elf32 ? 16 : 24, size_field = elf32 ? 20 : 32;
    uint64_t e_shoff;
    uint16_t e_type, e_machine, e_shnum, e_shstrndx;
    uint32_t index;
    uint32_t *section_map;  /* ELF section index -> 1 + Object section index, or 0 if dropped */
    uint32_t *symbol_map = NULL; /* ELF symbol index -> 1 + Object symbol index, or 0 if unusable */
    const char *shstrtab = NULL, *strtab = NULL, *symtab = NULL;
    uint64_t shstrtab_size, strtab_size = 0;
    uint32_t symtab_count = 0, symtab_section = 0;
    uint8_t kinds[R_AARCH64_TLSDESC_CALL + 1];
    bool riscv_alignment = false, need_symbol_map = mode == OBJECT_FULL;
    const char *error = NULL;

    if (!bytes_fit(length, 0, header_size)) return "truncated ELF header";
    if ((uint8_t)data[0] != 0x7f || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
        return "not an ELF file";
    if ((uint8_t)data[4] != (elf32 ? 1 : 2) || (uint8_t)data[5] != 1)
        return elf32 ? "not a little-endian ELF32 file" : "not a little-endian ELF64 file";
    e_type = read_u16(data + 16);
    e_machine = read_u16(data + 18);
    if (e_type != ET_REL) return "not a relocatable ELF object";
    if (e_machine != (uint16_t)machine)
        return riscv64 ? "not a RISC-V ELF object" : arm64 ? "not an AArch64 ELF object" :
               elf32 ? "not an i386 ELF object" : "not an x86-64 ELF object";
    if (riscv64) {
        object->elf_flags = read_u32(data + 48);
        if ((object->elf_flags & ~(uint32_t)EF_RISCV_RVC) != EF_RISCV_FLOAT_ABI_DOUBLE)
            return "the RISC-V linker requires LP64D objects";
    }
    e_shoff = elf32 ? read_u32(data + 32) : read_u64(data + 40);
    e_shnum = read_u16(data + header_size - 4);
    e_shstrndx = read_u16(data + header_size - 2);
    if (!e_shnum || e_shstrndx >= e_shnum || read_u16(data + header_size - 6) != section_size)
        return "malformed section header table";
    if (!bytes_fit(length, e_shoff, (uint64_t)e_shnum * section_size)) return "truncated section header table";

    { /* locate .shstrtab directly: nothing else needs it found via section_map */
        const char *shdr = data + e_shoff + (uint64_t)e_shstrndx * section_size;
        uint64_t offset = elf32 ? read_u32(shdr + offset_field) : read_u64(shdr + offset_field);
        uint64_t size = elf32 ? read_u32(shdr + size_field) : read_u64(shdr + size_field);
        if (!bytes_fit(length, offset, size)) return "truncated .shstrtab";
        shstrtab = data + offset;
        shstrtab_size = size;
    }

    section_map = arena_alloc(object->arena, e_shnum * sizeof *section_map);
    for (index = 1; index < e_shnum; index++) {
        const char *shdr = data + e_shoff + (uint64_t)index * section_size;
        uint32_t name_offset = read_u32(shdr), type = read_u32(shdr + 4);
        uint64_t flags = elf32 ? read_u32(shdr + 8) : read_u64(shdr + 8);
        uint64_t offset = elf32 ? read_u32(shdr + offset_field) : read_u64(shdr + offset_field);
        uint64_t size = elf32 ? read_u32(shdr + size_field) : read_u64(shdr + size_field);
        uint64_t addralign = elf32 ? read_u32(shdr + 32) : read_u64(shdr + 48);
        const char *name = elf_string(shstrtab, shstrtab_size, name_offset);
        if (!name) { error = "malformed section name"; goto done; }
        if (type == SHT_SYMTAB) {
            uint32_t link = read_u32(shdr + (elf32 ? 24 : 40));
            const char *strtab_shdr;
            uint64_t strtab_offset;
            if (symtab) { error = "more than one symbol table"; goto done; }
            if (!bytes_fit(length, offset, size)) { error = "truncated .symtab"; goto done; }
            if (size % entry_size || size / entry_size > UINT32_MAX) { error = "malformed .symtab size"; goto done; }
            symtab = data + offset;
            symtab_section = index;
            symtab_count = (uint32_t)(size / entry_size);
            if (link >= e_shnum) { error = "malformed .symtab link"; goto done; }
            strtab_shdr = data + e_shoff + (uint64_t)link * section_size;
            strtab_size = elf32 ? read_u32(strtab_shdr + size_field) : read_u64(strtab_shdr + size_field);
            strtab_offset = elf32 ? read_u32(strtab_shdr + offset_field) : read_u64(strtab_shdr + offset_field);
            if (!bytes_fit(length, strtab_offset, strtab_size)) {
                error = "truncated .strtab";
                goto done;
            }
            strtab = data + strtab_offset;
            continue; /* never itself an ObjSection */
        }
        if (!strcmp(name, ".note.GNU-stack") && (flags & SHF_EXECINSTR)) object->executable_stack = true;
        if (mode != OBJECT_INDEX) {
            bool bsd_note = type == SHT_NOTE && (flags & SHF_ALLOC) &&
                            (!strncmp(name, ".note.netbsd.", 13) || !strcmp(name, ".note.openbsd.ident"));
            bool unwind = keep_unwind && machine == ELF_MACHINE_X86_64 && type == SHT_X86_64_UNWIND;
            if (type == SHT_GROUP) {
                need_symbol_map = true; /* Group signatures can name local section symbols. */
                continue;
            }
            if (type == SHT_REL || type == SHT_RELA ||
                (!bsd_note && is_dropped_section(name, keep_unwind))) continue;
            if (type != SHT_PROGBITS && type != SHT_NOBITS && type != SHT_INIT_ARRAY &&
                type != SHT_FINI_ARRAY && type != SHT_PREINIT_ARRAY && !bsd_note && !unwind)
                continue;
        }
        {
            ObjSection section = {0};
            section.name = arena_strndup(object->arena, name, strlen(name));
            section.flags = (flags & SHF_WRITE ? OBJ_SECTION_WRITE : 0) |
                            (flags & SHF_EXECINSTR ? OBJ_SECTION_EXEC : 0) |
                            (flags & SHF_TLS ? OBJ_SECTION_TLS : 0) |
                            (type == SHT_NOBITS ? OBJ_SECTION_NOBITS : 0);
            if (addralign > UINT32_MAX || (addralign && (addralign & (addralign - 1)))) {
                error = "invalid ELF section alignment";
                goto done;
            }
            section.align = addralign ? (uint32_t)addralign : 1;
            if (type == SHT_NOBITS) {
                section.nobits_size = size;
            } else if (mode == OBJECT_FULL) {
                if (!bytes_fit(length, offset, size)) { error = "truncated section"; goto done; }
                if (size) buffer_put(&section.data, data + offset, (size_t)size);
            }
            VECTOR_PUSH(object->arena, object->sections, section);
            section_map[index] = object->sections.length;
        }
    }
    if (need_symbol_map) symbol_map = arena_alloc(object->arena, (size_t)symtab_count * sizeof *symbol_map);
    for (index = 1; index < symtab_count; index++) {
        ElfSymbol entry = elf_read_symbol(symtab + (uint64_t)index * entry_size, elf32);
        uint16_t shndx = entry.section;
        uint32_t obj_flags = 0, obj_section;
        uint64_t obj_offset = entry.value;
        const char *name;

        if (!need_symbol_map && (!entry.binding || !shndx)) continue;

        if (shndx == SHN_XINDEX) { error = "extended section indices not supported"; goto done; }
        if (entry.type == STT_SECTION) {
            if (shndx == SHN_UNDEF || shndx >= e_shnum || !section_map[shndx]) continue; /* a dropped section */
            name = object->sections.data[section_map[shndx] - 1].name;
            obj_section = section_map[shndx] - 1;
            obj_offset = 0;
            obj_flags |= OBJ_SYMBOL_SECTION;
        } else {
            const char *raw_name = elf_string(strtab, strtab_size, entry.name);
            if (!raw_name) { error = "malformed symbol name"; goto done; }
            name = arena_strndup(object->arena, raw_name, strlen(raw_name));
            if (shndx == SHN_UNDEF) {
                obj_section = OBJ_UNDEF;
                obj_offset = 0;
            } else if (shndx == SHN_ABS) {
                obj_section = OBJ_ABS;
            } else if (shndx == SHN_COMMON) {
                obj_section = OBJ_COMMON; /* The value holds the required alignment. */
            } else if (shndx < e_shnum && section_map[shndx]) {
                obj_section = section_map[shndx] - 1;
            } else if (shndx < e_shnum) {
                continue; /* defined only inside a section we dropped: unused, skip it */
            } else {
                error = "malformed symbol section index";
                goto done;
            }
        }
        if (entry.binding != STB_LOCAL) obj_flags |= OBJ_SYMBOL_GLOBAL;
        if (entry.binding == STB_WEAK) obj_flags |= OBJ_SYMBOL_WEAK;
        if (entry.type == STT_FUNC || entry.type == STT_GNU_IFUNC) obj_flags |= OBJ_SYMBOL_FUNCTION;
        if (entry.type == STT_GNU_IFUNC) obj_flags |= OBJ_SYMBOL_IFUNC;
        if (entry.visibility == STV_INTERNAL || entry.visibility == STV_HIDDEN) obj_flags |= OBJ_SYMBOL_HIDDEN;
        if (entry.visibility == STV_PROTECTED) obj_flags |= OBJ_SYMBOL_PROTECTED;
        {
            ObjSymbol symbol = {name, obj_flags, obj_section, obj_offset, entry.size};
            size_t name_length = strlen(name);
            VECTOR_PUSH(object->arena, object->symbols, symbol);
            if (symbol_map) symbol_map[index] = object->symbols.length;
            if (!map_get(&object->symbol_names, name, name_length))
                map_put(object->arena, &object->symbol_names, name, name_length, object->symbols.length);
        }
    }

    add_default_versions(object);
    if (!need_symbol_map) return NULL;
    if (mode == OBJECT_FULL) {
        memset(kinds, UINT8_MAX, sizeof kinds); /* OBJ_REL_PC32 is zero. */
        for (const ElfReloc *r = relocations_for(machine); r->type; r++) {
            if (r->type >= sizeof kinds) {
                error = "internal ELF relocation table exceeds its index";
                goto done;
            }
            kinds[r->type] = r->kind;
        }
    }
    for (index = 1; index < e_shnum; index++) {
        const char *shdr = data + e_shoff + (uint64_t)index * section_size;
        uint32_t type = read_u32(shdr + 4), info = read_u32(shdr + (elf32 ? 28 : 44));
        uint64_t offset = elf32 ? read_u32(shdr + offset_field) : read_u64(shdr + offset_field);
        uint64_t size = elf32 ? read_u32(shdr + size_field) : read_u64(shdr + size_field);
        ObjSection *target;
        uint64_t count, entry_index;
        if (type == SHT_GROUP) {
            uint32_t link = read_u32(shdr + (elf32 ? 24 : 40));
            const char *group, *key;
            ObjComdat *comdat = NULL;
            if (link != symtab_section || !info || info >= symtab_count || size < 4 || size % 4 ||
                !bytes_fit(length, offset, size)) {
                error = "malformed ELF section group";
                goto done;
            }
            group = data + offset;
            if (!(read_u32(group) & GRP_COMDAT)) continue;
            key = elf_string(strtab, strtab_size, read_u32(symtab + (uint64_t)info * entry_size));
            if (key && !*key && symbol_map[info])
                key = object->symbols.data[symbol_map[info] - 1].name;
            for (entry_index = 4; entry_index < size; entry_index += 4) {
                uint32_t section_index = read_u32(group + entry_index);
                if (!section_index || section_index >= e_shnum) {
                    error = "invalid ELF section group member";
                    goto done;
                }
                if (!section_map[section_index]) continue;
                target = &object->sections.data[section_map[section_index] - 1];
                if (target->comdat || !key || !*key) {
                    error = "invalid ELF COMDAT membership or signature";
                    goto done;
                }
                if (!comdat) {
                    comdat = arena_alloc(object->arena, sizeof *comdat);
                    comdat->key = arena_strndup(object->arena, key, strlen(key));
                    comdat->selection = OBJ_COMDAT_ANY;
                }
                target->comdat = comdat;
            }
            continue;
        }
        if (mode != OBJECT_FULL || (type != SHT_REL && type != SHT_RELA)) continue;
        if (info >= e_shnum || !section_map[info]) continue; /* relocations for a dropped section */
        if (type != (uint32_t)(elf32 ? SHT_REL : SHT_RELA)) {
            error = "unsupported ELF relocation section type";
            goto done;
        }
        if (!bytes_fit(length, offset, size)) { error = "truncated relocation section"; goto done; }
        if (size % reloc_size) { error = "malformed relocation section size"; goto done; }
        target = &object->sections.data[section_map[info] - 1];
        count = size / reloc_size;
        for (entry_index = 0; entry_index < count; entry_index++) {
            const char *rela = data + offset + entry_index * reloc_size;
            uint64_t r_offset = elf32 ? read_u32(rela) : read_u64(rela);
            uint64_t r_info = elf32 ? read_u32(rela + 4) : read_u64(rela + 8);
            uint32_t elf_symbol = (uint32_t)(r_info >> (elf32 ? 8 : 32));
            uint32_t type_code = elf32 ? (uint8_t)r_info : (uint32_t)r_info;
            int64_t addend;
            uint8_t kind;
            unsigned width;
            if (!type_code) continue; /* R_*_NONE */
            /* Keep instruction sizes. Alignment padding is resolved separately. */
            if (riscv64) {
                if (type_code == R_RISCV_RELAX || type_code == R_RISCV_TPREL_ADD) continue;
                if (type_code == R_RISCV_ALIGN) {
                    uint64_t padding = read_u64(rela + 16);
                    if (elf_symbol || !padding || r_offset > UINT32_MAX || padding > UINT32_MAX - r_offset ||
                        !bytes_fit(target->data.length, r_offset, padding)) {
                        error = "invalid RISC-V alignment relocation";
                        goto done;
                    }
                    ObjReloc align = {(uint32_t)r_offset, 0, OBJ_REL_RISCV_ALIGN, (int64_t)padding};
                    VECTOR_PUSH(object->arena, target->relocs, align);
                    riscv_alignment = true;
                    continue;
                }
            } else if (arm64) {
                if (type_code >= R_AARCH64_TLSDESC_LDR && type_code <= R_AARCH64_TLSDESC_CALL) continue;
            } else if (type_code == (uint32_t)(elf32 ? R_386_TLS_DESC_CALL : R_X86_64_TLSDESC_CALL)) {
                continue;
            }
            if (type_code >= sizeof kinds || kinds[type_code] == UINT8_MAX) {
                error = riscv64 ? "unsupported RISC-V ELF relocation type" :
                        arm64 ? "unsupported AArch64 ELF relocation type" :
                        elf32 ? "unsupported i386 ELF relocation type" : "unsupported x86-64 relocation type";
                goto done;
            }
            kind = kinds[type_code];
            if (!elf_symbol || elf_symbol >= symtab_count) {
                error = "relocation refers to an unusable symbol";
                goto done;
            }
            if (!symbol_map[elf_symbol]) {
                ElfSymbol entry = elf_read_symbol(symtab + (uint64_t)elf_symbol * entry_size, elf32);
                const char *name = elf_string(strtab, strtab_size, entry.name);
                uint16_t section = entry.section;
                if ((!name || !*name) && section < e_shnum)
                    name = elf_string(shstrtab, shstrtab_size,
                                      read_u32(data + e_shoff + (uint64_t)section * section_size));
                error = arena_printf(object->arena, "relocation in %s refers to an unusable symbol `%s`",
                                     target->name, name && *name ? name : "<unnamed>");
                goto done;
            }
            width = riscv64 ? riscv_reloc_width(kind) :
                    kind == OBJ_REL_ABS64 || kind == OBJ_REL_ARM64_PREL64 || kind >= OBJ_REL_PC64 ? 8 :
                    kind == OBJ_REL_ARM64_PREL16 || kind == OBJ_REL_ARM64_ABS16 ? 2 : 4;
            if (r_offset > UINT32_MAX || !bytes_fit(target->data.length, r_offset, width)) {
                error = "relocation out of bounds";
                goto done;
            }
            addend = elf32 ? (int32_t)read_u32(target->data.data + r_offset) : (int64_t)read_u64(rela + 16);
            { /* object_reloc always places a relocation at its section's current end, which is
               * exactly what a writer wants but never what a reader does -- a relocation can sit
               * anywhere in a section whose bytes already all exist, so this builds one directly. */
                ObjReloc reloc;
                reloc.offset = (uint32_t)r_offset;
                reloc.symbol = symbol_map[elf_symbol] - 1;
                reloc.kind = kind;
                reloc.addend = addend;
                VECTOR_PUSH(object->arena, target->relocs, reloc);
            }
        }
    }

done:
    if (!error && riscv_alignment) error = riscv64_resolve_alignment(object);
    return error;
}
