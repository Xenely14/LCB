/* Read and write thin x86-64 Mach-O relocatable objects. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "macho.h"
#include "object.h"
#include "link/shared.h"

#define MACHO_MAGIC64 0xfeedfacfu

enum {
    MACHO_OBJECT = 1, MACHO_DYLIB = 6, MACHO_SYMTAB = 2, MACHO_DYSYMTAB = 0xb,
    MACHO_ID_DYLIB = 0xd, MACHO_SEGMENT64 = 0x19, MACHO_BUILD_VERSION = 0x32,
    MACHO_NON_LAZY_POINTERS = 6, MACHO_STUBS = 8,
    MACHO_TLS_POINTERS = 0x14, MACHO_TLS_INIT_POINTERS = 0x15, MACHO_INIT_OFFSETS = 0x16,
    MACHO_N_STAB = 0xe0, MACHO_N_PEXT = 0x10, MACHO_N_TYPE = 0x0e, MACHO_N_EXT = 1,
    MACHO_N_UNDF = 0, MACHO_N_ABS = 2, MACHO_N_SECT = 0x0e,
    MACHO_N_WEAK_REF = 0x40, MACHO_N_WEAK_DEF = 0x80,
    MACHO_UNSIGNED = 0, MACHO_SIGNED = 1, MACHO_BRANCH = 2,
    MACHO_GOT_LOAD = 3, MACHO_GOT = 4, MACHO_SIGNED_1 = 6, MACHO_SIGNED_2 = 7, MACHO_SIGNED_4 = 8,
    MACHO_TLV = 9
};

typedef struct {
    uint64_t address, size;
    uint32_t section, base_symbol, relocation_offset, relocation_count;
} MachInputSection;

static const char *read_command(const char *data, size_t end, size_t *cursor) {
    const char *command;
    uint32_t size;
    if (!bytes_fit(end, *cursor, 8)) return NULL;
    command = data + *cursor;
    size = read_u32(command + 4);
    if (size < 8 || size % 8 || !bytes_fit(end, *cursor, size)) return NULL;
    *cursor += size;
    return command;
}

static const char *read_section(Object *object, MachInputSection *input, const char *header,
                                const char *data, size_t length, bool symbols_only) {
    uint32_t flags = read_u32(header + 64), kind = flags & MACHO_SECTION_TYPE;
    uint32_t offset = read_u32(header + 48), power = read_u32(header + 52);
    bool nobits = kind == MACHO_ZEROFILL || kind == MACHO_GB_ZEROFILL || kind == MACHO_TLS_BSS;
    char name[34];
    ObjSection section = {0};
    ObjSymbol base = {0};

    input->section = OBJ_UNDEF;
    input->address = read_u64(header + 32);
    input->size = read_u64(header + 40);
    input->relocation_offset = read_u32(header + 56);
    input->relocation_count = read_u32(header + 60);
    snprintf(name, sizeof name, "%.16s,%.16s", header + 16, header);
    if (!symbols_only) {
        if (!strncmp(name, "__DWARF,", 8) || !strncmp(name, "__LLVM,", 7) ||
            !strcmp(name, "__LD,__compact_unwind") || !strcmp(name, "__TEXT,__eh_frame"))
            return NULL;
        if ((kind >= MACHO_NON_LAZY_POINTERS && kind <= MACHO_STUBS) || kind == MACHO_TLS_POINTERS)
            return "Mach-O input sections with prebuilt dynamic stubs are not supported yet";
        if (kind == MACHO_TLS_INIT_POINTERS)
            return "Mach-O linking of TLS initializer tables is not supported yet";
        if (kind == MACHO_INIT_OFFSETS)
            return "Mach-O initializer offsets are not supported in relocatable objects";
    }
    if (power > 31) return "invalid Mach-O section alignment";
    if (!nobits && !bytes_fit(length, offset, input->size)) return "truncated Mach-O section";
    if (nobits && input->relocation_count) return "relocations in a Mach-O zero-fill section";
    if (!bytes_fit(length, input->relocation_offset, (uint64_t)input->relocation_count * 8))
        return "truncated Mach-O relocation table";

    section.name = arena_strndup(object->arena, name, strlen(name));
    section.align = 1u << power;
    section.macho_type = (uint8_t)kind;
    if (flags & MACHO_INSTRUCTIONS) section.flags |= OBJ_SECTION_EXEC;
    if (!strncmp(name, "__DATA,", 7) || !strncmp(name, "__DATA_CONST,", 13) || nobits)
        section.flags |= OBJ_SECTION_WRITE;
    if (kind == MACHO_TLS_DATA || kind == MACHO_TLS_BSS) section.flags |= OBJ_SECTION_TLS | OBJ_SECTION_WRITE;
    if (kind == MACHO_TLS_VARS) section.flags |= OBJ_SECTION_TLV_DESCRIPTORS | OBJ_SECTION_WRITE;
    if (kind == MACHO_INIT_POINTERS || kind == MACHO_TERM_POINTERS) section.flags |= OBJ_SECTION_WRITE;
    if (nobits) {
        section.flags |= OBJ_SECTION_NOBITS;
        section.nobits_size = input->size;
    } else if (!symbols_only && input->size) {
        buffer_put(&section.data, data + offset, (size_t)input->size);
    }
    input->section = object->sections.length;
    VECTOR_PUSH(object->arena, object->sections, section);
    /* A section-index relocation refers to this local symbol at offset zero. */
    input->base_symbol = object->symbols.length;
    base.name = section.name;
    base.section = input->section;
    VECTOR_PUSH(object->arena, object->symbols, base);
    return NULL;
}

static const char *read_symbols(Object *object, const MachInputSection *sections, uint32_t section_count,
                                const char *symbols, uint32_t count, const char *strings,
                                uint32_t string_length, uint32_t *symbol_map) {
    uint32_t index;
    for (index = 0; index < count; index++) {
        const char *entry = symbols + 16 * (size_t)index, *end;
        uint32_t offset = read_u32(entry);
        uint8_t type = (uint8_t)entry[4], ordinal = (uint8_t)entry[5];
        uint16_t description = (uint16_t)((uint8_t)entry[6] | (uint16_t)(uint8_t)entry[7] << 8);
        uint64_t value = read_u64(entry + 8);
        ObjSymbol symbol = {0};
        symbol_map[index] = OBJ_UNDEF;
        if (type & MACHO_N_STAB) continue;
        if (offset >= string_length || !(end = memchr(strings + offset, 0, string_length - offset)))
            return "invalid Mach-O symbol name";
        switch (type & MACHO_N_TYPE) {
        case MACHO_N_UNDF:
            symbol.section = value ? OBJ_COMMON : OBJ_UNDEF;
            symbol.size = value;
            if (value) symbol.offset = (uint64_t)1 << ((description >> 8) & 15);
            break;
        case MACHO_N_ABS:
            symbol.section = OBJ_ABS;
            symbol.offset = value;
            break;
        case MACHO_N_SECT: {
            const MachInputSection *input;
            if (!ordinal || ordinal > section_count) return "invalid Mach-O symbol section";
            input = &sections[ordinal - 1];
            if (input->section == OBJ_UNDEF) continue;
            if (value < input->address || value - input->address > input->size)
                return "Mach-O symbol outside its section";
            symbol.section = input->section;
            symbol.offset = value - input->address;
            if (object->sections.data[symbol.section].flags & OBJ_SECTION_EXEC)
                symbol.flags |= OBJ_SYMBOL_FUNCTION;
            break;
        }
        default: return "unsupported Mach-O symbol type";
        }
        if (type & MACHO_N_EXT) symbol.flags |= OBJ_SYMBOL_GLOBAL;
        if (type & MACHO_N_PEXT) symbol.flags |= OBJ_SYMBOL_HIDDEN;
        if (description & (MACHO_N_WEAK_REF | MACHO_N_WEAK_DEF)) symbol.flags |= OBJ_SYMBOL_WEAK;
        symbol.name = arena_strndup(object->arena, strings + offset, (size_t)(end - (strings + offset)));
        symbol_map[index] = object->symbols.length;
        VECTOR_PUSH(object->arena, object->symbols, symbol);
    }
    return NULL;
}

static int arm64_relocation(uint32_t type, uint32_t word, bool relative) {
    if (relative) {
        switch (type) {
        case MACHO_ARM64_BRANCH26: return OBJ_REL_ARM64_CALL26;
        case MACHO_ARM64_PAGE21: return OBJ_REL_ARM64_ADRP;
        case MACHO_ARM64_GOT_PAGE21: return OBJ_REL_ARM64_GOT_PAGE;
        case MACHO_ARM64_TLVP_PAGE21: return OBJ_REL_ARM64_TLV_PAGE;
        default: return -1;
        }
    }
    switch (type) {
    case MACHO_ARM64_GOT_PAGEOFF12: return OBJ_REL_ARM64_GOT_LO12;
    case MACHO_ARM64_TLVP_PAGEOFF12: return OBJ_REL_ARM64_TLV_LO12;
    case MACHO_ARM64_PAGEOFF12:
        if ((word & 0x7f000000u) == 0x11000000u) return OBJ_REL_ARM64_LO12; /* add */
        if ((word & 0x3b000000u) == 0x39000000u) {
            unsigned scale = (word & 0x04800000u) == 0x04800000u ? 4 : word >> 30;
            return (int)(OBJ_REL_ARM64_LO12 + scale);
        }
        break;
    default: break;
    }
    return -1;
}

static const char *read_relocations(Object *object, const MachInputSection *sections, uint32_t section_count,
                                    const char *data, uint32_t symbol_count, const uint32_t *symbol_map,
                                    bool arm64) {
    uint32_t index;
    for (index = 0; index < section_count; index++) {
        const MachInputSection *input = &sections[index];
        ObjSection *section;
        uint32_t relocation_index;
        if (input->section == OBJ_UNDEF) continue;
        section = &object->sections.data[input->section];
        for (relocation_index = 0; relocation_index < input->relocation_count; relocation_index++) {
            const char *record = data + input->relocation_offset + (size_t)relocation_index * 8;
            uint32_t offset = read_u32(record), fields = read_u32(record + 4);
            uint32_t target, type;
            unsigned width;
            bool relative, external, paired = false;
            ObjReloc reloc = {0};
            uint64_t addend = 0;

            if (arm64 && (fields >> 28) == MACHO_ARM64_ADDEND) {
                uint32_t immediate = fields & 0xffffffu;
                addend = (uint64_t)((int64_t)immediate - (immediate & 0x800000u ? 0x1000000 : 0));
                if ((fields & 0x0f000000u) != 0x04000000u || ++relocation_index == input->relocation_count ||
                    read_u32(record + 8) != offset)
                    return "invalid Mach-O ARM64 relocation addend pair";
                fields = read_u32(record + 12);
                paired = true;
            }
            target = fields & 0x00ffffffu;
            type = fields >> 28;
            width = 1u << ((fields >> 25) & 3);
            relative = (fields & 0x01000000u) != 0;
            external = (fields & 0x08000000u) != 0;
            if (offset > INT32_MAX || !bytes_fit(section->data.length, offset, width))
                return "Mach-O relocation outside its section";
            if (type == MACHO_UNSIGNED && !relative && (width == 4 || width == 8)) {
                if (paired) return "invalid Mach-O ARM64 absolute relocation addend pair";
                reloc.kind = width == 8 ? OBJ_REL_ABS64 : OBJ_REL_ABS32;
            } else if (arm64) {
                int kind = width == 4 && external ? arm64_relocation(type, read_u32(section->data.data + offset),
                                                                      relative) : -1;
                if (kind < 0 || (paired && type != MACHO_ARM64_BRANCH26 && type != MACHO_ARM64_PAGE21 &&
                                 type != MACHO_ARM64_PAGEOFF12))
                    return "unsupported ARM64 Mach-O relocation";
                reloc.kind = (uint8_t)kind;
            } else if (relative && width == 4) {
                if (type == MACHO_BRANCH)
                    reloc.kind = OBJ_REL_PLT32;
                else if (type == MACHO_SIGNED || (type >= MACHO_SIGNED_1 && type <= MACHO_SIGNED_4))
                    reloc.kind = OBJ_REL_PC32;
                else if (external && (type == MACHO_GOT_LOAD || type == MACHO_GOT))
                    reloc.kind = OBJ_REL_GOT32;
                else if (external && type == MACHO_TLV)
                    reloc.kind = OBJ_REL_TLV32;
                else
                    return "unsupported x86-64 Mach-O relocation kind";
            } else {
                return "unsupported x86-64 Mach-O relocation kind";
            }
            if (!arm64 || type == MACHO_UNSIGNED)
                addend = width == 8 ? read_u64(section->data.data + offset)
                                    : (uint64_t)(int64_t)(int32_t)read_u32(section->data.data + offset);
            if (external) {
                if (target >= symbol_count || symbol_map[target] == OBJ_UNDEF)
                    return "Mach-O relocation refers to an unavailable symbol";
                reloc.symbol = symbol_map[target];
                if (relative && !arm64) addend -= 4; /* x86 RIP points past the displacement. */
            } else {
                const MachInputSection *target_section;
                if (!target || target > section_count) return "invalid Mach-O relocation section";
                target_section = &sections[target - 1];
                if (target_section->section == OBJ_UNDEF)
                    return "Mach-O relocation refers to an unavailable section";
                reloc.symbol = target_section->base_symbol;
                addend -= target_section->address;
                if (relative) addend += input->address + offset;
            }
            reloc.offset = offset;
            reloc.addend = (int64_t)addend;
            VECTOR_PUSH(object->arena, section->relocs, reloc);
        }
    }
    return NULL;
}

const char *macho_read(Object *object, bool arm64, const char *data, size_t length, bool symbols_only) {
    MachInputSection sections[MACHO_MAX_SECTIONS];
    uint32_t commands, section_count = 0, index;
    uint32_t symbol_offset = 0, symbol_count = 0, string_offset = 0, string_length = 0;
    uint32_t *symbol_map;
    size_t cursor = 32, command_end;
    bool have_symtab = false;
    const char *error;

    if (length < cursor || read_u32(data) != MACHO_MAGIC64 ||
        read_u32(data + 4) != (arm64 ? MACHO_CPU_ARM64 : MACHO_CPU_X86_64) ||
        read_u32(data + 12) != MACHO_OBJECT)
        return arm64 ? "not a macOS ARM64 Mach-O object" : "not a little-endian x86-64 Mach-O object";
    if (arm64 && (read_u32(data + 8) & 0x00ffffffu) != 0)
        return "unsupported ARM64 Mach-O CPU subtype";
    commands = read_u32(data + 16);
    if (!bytes_fit(length, cursor, read_u32(data + 20))) return "truncated Mach-O load commands";
    command_end = cursor + read_u32(data + 20);
    for (index = 0; index < commands; index++) {
        const char *command = read_command(data, command_end, &cursor);
        uint32_t kind, size;
        if (!command) return "invalid Mach-O load command size";
        kind = read_u32(command);
        size = read_u32(command + 4);
        if (kind == MACHO_SEGMENT64) {
            uint32_t count, entry;
            if (size < 72) return "truncated Mach-O segment command";
            count = read_u32(command + 64);
            if (count > MACHO_MAX_SECTIONS - section_count || !bytes_fit(size, 72, (uint64_t)count * 80))
                return "invalid Mach-O section table";
            for (entry = 0; entry < count; entry++) {
                error = read_section(object, &sections[section_count++], command + 72 + 80 * entry,
                                     data, length, symbols_only);
                if (error) return error;
            }
        } else if (kind == MACHO_SYMTAB) {
            if (have_symtab || size < 24) return "invalid Mach-O symbol table command";
            have_symtab = true;
            symbol_offset = read_u32(command + 8);
            symbol_count = read_u32(command + 12);
            string_offset = read_u32(command + 16);
            string_length = read_u32(command + 20);
        } else if (kind == MACHO_BUILD_VERSION && (size < 24 || read_u32(command + 8) != 1)) {
            return "Mach-O object was not assembled for macOS";
        }
    }
    if (cursor != command_end) return "invalid Mach-O load command list";
    if (!bytes_fit(length, symbol_offset, (uint64_t)symbol_count * 16) || !bytes_fit(length, string_offset, string_length))
        return "truncated Mach-O symbol or string table";
    symbol_map = arena_alloc(object->arena, (size_t)symbol_count * sizeof *symbol_map);
    error = read_symbols(object, sections, section_count, data + symbol_offset, symbol_count,
                         data + string_offset, string_length, symbol_map);
    if (error || symbols_only) return error;
    return read_relocations(object, sections, section_count, data, symbol_count, symbol_map, arm64);
}

enum { MACHO_LOCAL_SYMBOL, MACHO_DEFINED_SYMBOL, MACHO_UNDEFINED_SYMBOL, MACHO_SYMBOL_GROUPS };

typedef struct {
    const ObjSection *input;
    uint64_t address, offset, size, relocations;
} MachObjectSection;

typedef struct {
    MachObjectSection sections[MACHO_MAX_SECTIONS];
    uint8_t ordinals[MACHO_MAX_SECTIONS];
    uint32_t symbol_counts[MACHO_SYMBOL_GROUPS];
    uint64_t data_offset, data_size, memory_size, symbol_offset, string_offset, file_size;
} MachObjectLayout;

static uint32_t symbol_group(const ObjSymbol *symbol) {
    if (symbol->section == OBJ_UNDEF || symbol->section == OBJ_COMMON) return MACHO_UNDEFINED_SYMBOL;
    return symbol->flags & OBJ_SYMBOL_GLOBAL ? MACHO_DEFINED_SYMBOL : MACHO_LOCAL_SYMBOL;
}

static bool layout_object(const Object *object, MachObjectLayout *layout, uint64_t header_size) {
    uint32_t index, pass, ordinal = 0, alignment = 1;
    uint64_t cursor, strings = 1;
    if (object->sections.length > MACHO_MAX_SECTIONS || object->symbols.length > 0x01000000u) return false;
    for (index = 0; index < object->sections.length; index++) {
        const ObjSection *section = &object->sections.data[index];
        const char *custom = strchr(section->name, ',');
        if (custom && strlen(custom + 1) > MACHO_SECTION_NAME_SIZE) return false;
        if (!section->align || (section->align & (section->align - 1))) return false;
        if (!(section->flags & OBJ_SECTION_NOBITS) && alignment < section->align) alignment = section->align;
    }
    layout->data_offset = round_up(header_size, alignment);
    for (pass = 0; pass <= 1; pass++) {
        for (index = 0; index < object->sections.length; index++) {
            const ObjSection *input = &object->sections.data[index];
            bool nobits = (input->flags & OBJ_SECTION_NOBITS) != 0;
            MachObjectSection *section;
            if (nobits != (pass != 0)) continue;
            section = &layout->sections[ordinal++];
            layout->ordinals[index] = (uint8_t)ordinal;
            section->input = input;
            section->address = round_up(layout->memory_size, input->align);
            section->size = nobits ? input->nobits_size : input->data.length;
            if (!bytes_fit(UINT32_MAX, section->address, section->size) || (nobits && input->relocs.length)) return false;
            if (!nobits) section->offset = layout->data_offset + section->address;
            layout->memory_size = section->address + section->size;
        }
        if (!pass) layout->data_size = layout->memory_size;
    }
    cursor = round_up(layout->data_offset + layout->data_size, 8);
    for (index = 0; index < object->sections.length; index++) {
        MachObjectSection *section = &layout->sections[index];
        if (section->input->relocs.length) section->relocations = cursor;
        cursor += (uint64_t)section->input->relocs.length * 8;
    }
    layout->symbol_offset = cursor;
    layout->string_offset = cursor + (uint64_t)object->symbols.length * 16;
    if (layout->string_offset > UINT32_MAX) return false;
    for (index = 0; index < object->symbols.length; index++) {
        const ObjSymbol *symbol = &object->symbols.data[index];
        strings += strlen(symbol->name) + 1;
        if (strings > UINT32_MAX) return false;
        layout->symbol_counts[symbol_group(symbol)]++;
    }
    layout->file_size = layout->string_offset + round_up(strings, 8);
    return layout->file_size <= UINT32_MAX;
}

static void write_object_section(char *header, const MachObjectSection *section) {
    const ObjSection *input = section->input;
    const char *custom = strchr(input->name, ',');
    const char *name = "__const", *segment = "__TEXT";
    uint32_t flags = 0;
    if (input->flags & OBJ_SECTION_EXEC) {
        name = "__text";
        flags = MACHO_INSTRUCTIONS;
    } else if (input->flags & OBJ_SECTION_WRITE) {
        segment = "__DATA";
        if (input->flags & OBJ_SECTION_TLS) {
            bool nobits = (input->flags & OBJ_SECTION_NOBITS) != 0;
            name = nobits ? "__thread_bss" : "__thread_data";
            flags = nobits ? MACHO_TLS_BSS : MACHO_TLS_DATA;
        } else if (input->flags & OBJ_SECTION_TLV_DESCRIPTORS) {
            name = "__thread_vars";
            flags = MACHO_TLS_VARS;
        } else if (input->flags & OBJ_SECTION_NOBITS) {
            name = "__bss";
            flags = MACHO_ZEROFILL;
        } else if (strcmp(input->name, ".data.rel.ro")) {
            name = "__data";
        }
    }
    if (custom) name = custom + 1;
    memcpy(header, name, strlen(name));
    memcpy(header + 16, segment, strlen(segment));
    put_word(header + 32, section->address, 8);
    put_word(header + 40, section->size, 8);
    put_word(header + 48, section->offset, 4);
    put_word(header + 52, alignment_power(input->align), 4);
    put_word(header + 56, section->relocations, 4);
    put_word(header + 60, input->relocs.length, 4);
    put_word(header + 64, flags, 4);
}

static void write_object_header(char *image, const Object *object, const MachObjectLayout *layout,
                                uint64_t header_size, bool arm64) {
    uint32_t count = object->sections.length, index;
    uint64_t segment_size = 72 + 80 * (uint64_t)count;
    char *command = image + 32;
    put_word(image, MACHO_MAGIC64, 4);
    put_word(image + 4, arm64 ? MACHO_CPU_ARM64 : MACHO_CPU_X86_64, 4);
    put_word(image + 8, arm64 ? 0 : 3, 4); /* CPU_SUBTYPE_*_ALL */
    put_word(image + 12, MACHO_OBJECT, 4);
    put_word(image + 16, 4, 4);
    put_word(image + 20, header_size - 32, 4);
    put_word(image + 24, 0x2000, 4); /* MH_SUBSECTIONS_VIA_SYMBOLS */

    put_word(command, MACHO_SEGMENT64, 4);
    put_word(command + 4, segment_size, 4);
    put_word(command + 32, layout->memory_size, 8);
    put_word(command + 40, layout->data_offset, 8);
    put_word(command + 48, layout->data_size, 8);
    put_word(command + 56, 7, 4);
    put_word(command + 60, 7, 4);
    put_word(command + 64, count, 4);
    for (index = 0; index < count; index++)
        write_object_section(command + 72 + index * 80, &layout->sections[index]);

    command += segment_size;
    put_word(command, MACHO_BUILD_VERSION, 4);
    put_word(command + 4, 24, 4);
    put_word(command + 8, 1, 4); /* macOS */
    put_word(command + 12, 0x000d0000, 4); /* macOS 13.0 */

    command += 24;
    put_word(command, MACHO_SYMTAB, 4);
    put_word(command + 4, 24, 4);
    put_word(command + 8, layout->symbol_offset, 4);
    put_word(command + 12, object->symbols.length, 4);
    put_word(command + 16, layout->string_offset, 4);
    put_word(command + 20, layout->file_size - layout->string_offset, 4);

    command += 24;
    put_word(command, MACHO_DYSYMTAB, 4);
    put_word(command + 4, 80, 4);
    put_word(command + 12, layout->symbol_counts[MACHO_LOCAL_SYMBOL], 4);
    put_word(command + 16, layout->symbol_counts[MACHO_LOCAL_SYMBOL], 4);
    put_word(command + 20, layout->symbol_counts[MACHO_DEFINED_SYMBOL], 4);
    put_word(command + 24, layout->symbol_counts[MACHO_LOCAL_SYMBOL] + layout->symbol_counts[MACHO_DEFINED_SYMBOL], 4);
    put_word(command + 28, layout->symbol_counts[MACHO_UNDEFINED_SYMBOL], 4);
}

static bool write_object_symbols(char *image, const Object *object, const MachObjectLayout *layout,
                                 uint32_t *remap) {
    uint32_t index, string = 1, locals = layout->symbol_counts[MACHO_LOCAL_SYMBOL];
    uint32_t slots[] = {0, locals, locals + layout->symbol_counts[MACHO_DEFINED_SYMBOL]};
    for (index = 0; index < object->symbols.length; index++) {
        const ObjSymbol *symbol = &object->symbols.data[index];
        uint32_t group = symbol_group(symbol), slot = slots[group]++, type = MACHO_N_SECT;
        unsigned ordinal = 0, desc = 0;
        uint64_t value = symbol->offset;
        size_t name_length = strlen(symbol->name) + 1;
        char *entry = image + layout->symbol_offset + (uint64_t)slot * 16;

        if (symbol->section == OBJ_UNDEF || symbol->section == OBJ_COMMON) {
            type = MACHO_N_UNDF;
            value = symbol->section == OBJ_COMMON ? symbol->size : 0;
            if (symbol->section == OBJ_COMMON) {
                if (!symbol->offset || symbol->offset > 32768 || (symbol->offset & (symbol->offset - 1))) return false;
                desc = alignment_power((uint32_t)symbol->offset) << 8;
            }
        } else if (symbol->section == OBJ_ABS) {
            type = MACHO_N_ABS;
        } else {
            const MachObjectSection *section;
            if (symbol->section >= object->sections.length) return false;
            ordinal = layout->ordinals[symbol->section];
            section = &layout->sections[ordinal - 1];
            if (symbol->offset > section->size) return false;
            value += section->address;
        }
        if (group != MACHO_LOCAL_SYMBOL) type |= MACHO_N_EXT;
        if (symbol->flags & OBJ_SYMBOL_WEAK) desc |= type == (MACHO_N_UNDF | MACHO_N_EXT) ? MACHO_N_WEAK_REF
                                                                                       : MACHO_N_WEAK_DEF;
        if (symbol->flags & OBJ_SYMBOL_HIDDEN) type |= MACHO_N_PEXT;
        put_word(entry, string, 4);
        put_word(entry + 4, type, 1);
        put_word(entry + 5, ordinal, 1);
        put_word(entry + 6, desc, 2);
        put_word(entry + 8, value, 8);
        memcpy(image + layout->string_offset + string, symbol->name, name_length);
        string += (uint32_t)name_length;
        remap[index] = slot;
    }
    return true;
}

static bool write_arm64_relocation(char *entry, const ObjReloc *reloc, uint32_t fields) {
    uint32_t type;
    switch (reloc->kind) {
    case OBJ_REL_ARM64_CALL26:
    case OBJ_REL_ARM64_JUMP26: type = MACHO_ARM64_BRANCH26; break;
    case OBJ_REL_ARM64_ADRP: type = MACHO_ARM64_PAGE21; break;
    case OBJ_REL_ARM64_LO12: case OBJ_REL_ARM64_LO12_32:
    case OBJ_REL_ARM64_LO12_64: type = MACHO_ARM64_PAGEOFF12; break;
    case OBJ_REL_ARM64_GOT_PAGE: type = MACHO_ARM64_GOT_PAGE21; break;
    case OBJ_REL_ARM64_GOT_LO12: type = MACHO_ARM64_GOT_PAGEOFF12; break;
    case OBJ_REL_ARM64_TLV_PAGE: type = MACHO_ARM64_TLVP_PAGE21; break;
    case OBJ_REL_ARM64_TLV_LO12: type = MACHO_ARM64_TLVP_PAGEOFF12; break;
    default: return false;
    }
    if (reloc->addend) return false;
    if (type == MACHO_ARM64_BRANCH26 || type == MACHO_ARM64_PAGE21 ||
        type == MACHO_ARM64_GOT_PAGE21 || type == MACHO_ARM64_TLVP_PAGE21)
        fields |= 0x01000000u;
    put_word(entry, reloc->offset, 4);
    put_word(entry + 4, fields | 2u << 25 | type << 28, 4);
    return true;
}

static bool write_object_relocation(char *entry, char *bytes, const ObjReloc *reloc,
                                    uint32_t symbol, bool arm64) {
    uint64_t addend = (uint64_t)reloc->addend;
    uint32_t type, fields = symbol | 0x08000000u; /* r_extern: symbol table index */
    unsigned width = 4;
    if (reloc->kind == OBJ_REL_ABS64 || reloc->kind == OBJ_REL_ABS32) {
        type = MACHO_UNSIGNED;
        if (reloc->kind == OBJ_REL_ABS64) width = 8;
    } else if (arm64) {
        return write_arm64_relocation(entry, reloc, fields);
    } else {
        fields |= 0x01000000u; /* r_pcrel */
        addend += 4; /* Mach-O measures from the end of the field. */
        switch (reloc->kind) {
        case OBJ_REL_PC32:
            switch (reloc->addend) {
            case -5: type = MACHO_SIGNED_1; break;
            case -6: type = MACHO_SIGNED_2; break;
            case -8: type = MACHO_SIGNED_4; break;
            default: type = MACHO_SIGNED; break;
            }
            break;
        case OBJ_REL_PLT32: type = MACHO_BRANCH; break;
        case OBJ_REL_GOT32: type = MACHO_GOT; break;
        case OBJ_REL_TLV32: type = MACHO_TLV; break;
        default: return false;
        }
    }
    if (width == 4 && addend > INT32_MAX && addend < (uint64_t)(int64_t)INT32_MIN) return false;
    fields |= (width == 8 ? 3u : 2u) << 25 | type << 28;
    put_word(bytes + reloc->offset, addend, width);
    put_word(entry, reloc->offset, 4);
    put_word(entry + 4, fields, 4);
    return true;
}

static bool write_object_contents(char *image, const Object *object, const MachObjectLayout *layout,
                                  const uint32_t *remap, bool arm64) {
    uint32_t index;
    for (index = 0; index < object->sections.length; index++) {
        const MachObjectSection *section = &layout->sections[index];
        const ObjSection *input = section->input;
        uint32_t remaining = input->relocs.length;
        char *bytes = image + section->offset, *records = image + section->relocations;
        if (section->offset && section->size) memcpy(bytes, input->data.data, (size_t)section->size);
        while (remaining) {
            const ObjReloc *reloc = &input->relocs.data[--remaining];
            unsigned width = reloc->kind == OBJ_REL_ABS64 ? 8 : 4;
            if (reloc->symbol >= object->symbols.length || reloc->offset > INT32_MAX ||
                !bytes_fit(section->size, reloc->offset, width) ||
                !write_object_relocation(records, bytes, reloc, remap[reloc->symbol], arm64)) return false;
            records += 8;
        }
    }
    return true;
}

char *macho_write(const Object *object, bool arm64, size_t *length) {
    MachObjectLayout layout = {0};
    uint64_t header_size = 32 + 72 + 80 * (uint64_t)object->sections.length + 24 + 24 + 80;
    uint32_t count = object->symbols.length, *remap;
    char *image;
    if (!layout_object(object, &layout, header_size)) return NULL;
    remap = malloc((count ? count : 1) * sizeof *remap);
    image = calloc((size_t)layout.file_size, 1);
    if (!remap || !image) abort();
    write_object_header(image, object, &layout, header_size, arm64);
    if (!write_object_symbols(image, object, &layout, remap) ||
        !write_object_contents(image, object, &layout, remap, arm64)) {
        free(image);
        image = NULL;
    } else if (length) {
        *length = (size_t)layout.file_size;
    }
    free(remap);
    return image;
}

bool macho_is_dylib(const char *data, size_t length) {
    return length >= 16 && read_u32(data) == MACHO_MAGIC64 && read_u32(data + 12) == MACHO_DYLIB;
}

const char *macho_dylib_read(SharedLibrary *library, Arena *arena, const char *data, size_t length, bool arm64) {
    const char *symbols = NULL, *exports = NULL;
    size_t cursor = 32, command_end;
    uint32_t commands, index, symbol_offset, symbol_count, string_offset, string_length;
    uint32_t first_export, export_count;

    *library = (SharedLibrary){0};
    if (length < cursor || !macho_is_dylib(data, length) ||
        read_u32(data + 4) != (arm64 ? MACHO_CPU_ARM64 : MACHO_CPU_X86_64))
        return arm64 ? "not a macOS ARM64 Mach-O dylib" : "not a little-endian x86-64 Mach-O dylib";
    commands = read_u32(data + 16);
    if (!bytes_fit(length, cursor, read_u32(data + 20))) return "truncated Mach-O dylib load commands";
    command_end = cursor + read_u32(data + 20);
    for (index = 0; index < commands; index++) {
        const char *command = read_command(data, command_end, &cursor);
        uint32_t size;
        if (!command) return "invalid Mach-O dylib load command size";
        size = read_u32(command + 4);
        switch (read_u32(command)) {
        case MACHO_ID_DYLIB: {
            uint32_t offset;
            const char *end;
            if (size < 24 || library->soname) return "invalid Mach-O dylib identification command";
            offset = read_u32(command + 8);
            if (offset < 24 || offset >= size || !(end = memchr(command + offset, 0, size - offset)) ||
                end == command + offset) return "invalid Mach-O dylib install name";
            library->soname = arena_strndup(arena, command + offset, (size_t)(end - (command + offset)));
            library->current_version = read_u32(command + 16);
            library->compatibility_version = read_u32(command + 20);
            break;
        }
        case MACHO_SYMTAB:
            if (size < 24 || symbols) return "invalid Mach-O dylib symbol table command";
            symbols = command;
            break;
        case MACHO_DYSYMTAB:
            if (size < 80 || exports) return "invalid Mach-O dylib dynamic symbol table command";
            exports = command;
            break;
        case MACHO_BUILD_VERSION:
            if (size < 24 || read_u32(command + 8) != 1) return "Mach-O dylib was not linked for macOS";
            break;
        }
    }
    if (cursor != command_end || !library->soname) return "missing or invalid Mach-O dylib identification";
    if (!symbols || !exports) return "Mach-O dylib needs an exported symbol table";
    symbol_offset = read_u32(symbols + 8);
    symbol_count = read_u32(symbols + 12);
    string_offset = read_u32(symbols + 16);
    string_length = read_u32(symbols + 20);
    first_export = read_u32(exports + 16);
    export_count = read_u32(exports + 20);
    if (!bytes_fit(length, symbol_offset, (uint64_t)symbol_count * 16) ||
        !bytes_fit(length, string_offset, string_length) || !bytes_fit(symbol_count, first_export, export_count))
        return "invalid Mach-O dylib symbol or string table";

    for (index = 0; index < export_count; index++) {
        const char *entry = data + symbol_offset + (size_t)(first_export + index) * 16;
        const char *name, *end;
        uint32_t offset = read_u32(entry);
        uint8_t type = (uint8_t)entry[4], kind = type & MACHO_N_TYPE;
        SharedSymbol symbol = {0};
        if (!(type & MACHO_N_EXT) || (type & (MACHO_N_STAB | MACHO_N_PEXT)) ||
            (kind != MACHO_N_SECT && kind != MACHO_N_ABS)) continue;
        if (offset >= string_length) return "invalid Mach-O dylib symbol name";
        name = data + string_offset + offset;
        end = memchr(name, 0, string_length - offset);
        if (!end || end == name) return "invalid Mach-O dylib symbol name";
        symbol.name = arena_strndup(arena, name, (size_t)(end - name));
        symbol.weak = ((uint8_t)entry[6] & MACHO_N_WEAK_DEF) != 0;
        VECTOR_PUSH(arena, library->symbols, symbol);
    }
    return NULL;
}
