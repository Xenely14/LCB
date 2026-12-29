/* Link Mach-O executables and dylibs with eager binding. */
#include <stdlib.h>
#include <string.h>

#include "object/bytes.h"
#include "link.h"
#include "object/macho.h"

#define MACHO_MAGIC64 0xfeedfacfu
#define MACHO_BASE UINT64_C(0x100000000)
#define MACHO_DYLD_INFO 0x80000022u
#define MACHO_MAIN 0x80000028u
#define MACHO_SYSTEM "/usr/lib/libSystem.B.dylib"

enum {
    MACH_TEXT, MACH_STUBS, MACH_CONST, MACH_DATA, MACH_GOT, MACH_TLV, MACH_TDATA, MACH_TBSS, MACH_BSS,
    MACH_STANDARD_SECTIONS
};
enum {
    MACH_TEXT_GROUP, MACH_DATA_GROUP, MACH_TLS_DATA_GROUP, MACH_TLS_BSS_GROUP, MACH_BSS_GROUP,
    MACH_SECTION_GROUPS
};
enum {
    MACH_HEADER_SIZE = 32,
    MACH_SEGMENT_SIZE = 72,
    MACH_SECTION_SIZE = 80,
    MACH_COMMON_COMMANDS = 5,
    MACH_COMMON_COMMAND_SIZE = 48 + 24 + 80 + 24 + 24,
    MACH_EXEC_COMMAND_SIZE = 32 + 24,
    MACH_DYLIB_COMMAND_SIZE = 24,
    MACH_SIGNATURE_COMMAND_SIZE = 16,
    MACH_MAX_DYLIBS = 253,
    MACH_TLV_DESC_SIZE = 24,
    MACH_TLV_DESC_OFFSET = 16,
    MACH_WEAK_DEFINES = 0x8000,
    MACH_HAS_TLV_DESCRIPTORS = 0x800000,
    MACH_EXPORT_THREAD_LOCAL = 1,
    MACH_EXPORT_ABSOLUTE = 2,
    MACH_EXPORT_WEAK = 4,
    MACH_BIND_ORDINAL = 0x10,
    MACH_BIND_ORDINAL_ULEB = 0x20,
    MACH_BIND_SYMBOL = 0x40,
    MACH_BIND_TYPE_POINTER = 0x51,
    MACH_BIND_ADDEND = 0x60,
    MACH_BIND_SEGMENT = 0x70,
    MACH_BIND_DO = 0x90,
    MACH_REBASE_TYPE_POINTER = 0x11,
    MACH_REBASE_SEGMENT = 0x20,
    MACH_REBASE_ONE = 0x51
};

typedef struct {
    const char *name;
    Buffer bytes;
    uint64_t size, offset, address;
    uint32_t flags, align, ordinal;
    bool writable;
} MachOutput;

static const MachOutput standard_sections[MACH_STANDARD_SECTIONS] = {
    [MACH_TEXT] = {.name = "__text", .flags = MACHO_INSTRUCTIONS},
    [MACH_STUBS] = {.name = "__import_jumps", .flags = MACHO_INSTRUCTIONS},
    [MACH_CONST] = {.name = "__const"},
    [MACH_DATA] = {.name = "__data", .writable = true},
    [MACH_GOT] = {.name = "__got", .writable = true},
    [MACH_TLV] = {.name = "__thread_vars", .flags = MACHO_TLS_VARS, .writable = true},
    [MACH_TDATA] = {.name = "__thread_data", .flags = MACHO_TLS_DATA, .writable = true},
    [MACH_TBSS] = {.name = "__thread_bss", .flags = MACHO_TLS_BSS, .writable = true},
    [MACH_BSS] = {.name = "__bss", .flags = MACHO_ZEROFILL, .writable = true}
};

typedef struct {
    uint32_t object, symbol;
} MachGotSlot;

typedef struct {
    Linker *linker;
    const char *install_name;
    VECTOR(MachOutput) sections;
    uint32_t section_order[MACHO_MAX_SECTIONS];
    VECTOR(MachGotSlot) got_slots;
    Buffer bindings, rebases;
    int64_t bind_addend;
    bool implicit_system;
    unsigned page_size, stub_size;
    uint32_t text_count, data_count, file_count, library_count;
    uint64_t library_commands_size;
    uint64_t base, header_size, data_start, data_end, data_limit, linkedit_offset, linkedit_address;
    uint64_t tls_start, tls_size;
} MachLayout;

typedef struct {
    const char *name;
    uint64_t address;
    uint8_t flags;
} MachExport;

typedef struct {
    uint32_t first_export, end_export, first_child, end_child;
    size_t prefix;
    uint64_t offset;
} MachExportNode;

typedef struct {
    Buffer symbols, strings, export_trie;
    VECTOR(MachExport) exports;
    uint64_t bind_offset, export_offset, symbol_offset;
    uint32_t definitions;
    bool weak_definitions;
} MachTables;

static uint32_t standard_section(const ObjSection *section) {
    if (section->flags & OBJ_SECTION_TLV_DESCRIPTORS) return MACH_TLV;
    if (section->flags & OBJ_SECTION_TLS)
        return section->flags & OBJ_SECTION_NOBITS ? MACH_TBSS : MACH_TDATA;
    if (section->flags & OBJ_SECTION_EXEC) return MACH_TEXT;
    if (section->flags & OBJ_SECTION_NOBITS) return MACH_BSS;
    if (section->flags & OBJ_SECTION_WRITE) return MACH_DATA;
    return MACH_CONST;
}

static const char *select_section(MachLayout *layout, const ObjSection *input, uint32_t *target) {
    const char *name = strchr(input->name, ',');
    uint32_t kind = input->macho_type, index;
    MachOutput section = {.writable = (input->flags & OBJ_SECTION_WRITE) != 0};
    *target = standard_section(input);
    if (kind == MACHO_INIT_POINTERS || kind == MACHO_TERM_POINTERS) {
        section.name = kind == MACHO_INIT_POINTERS ? "__mod_init_func" : "__mod_term_func";
    } else {
        /* Literal pools and other object-level section kinds keep their usual layout. */
        if (!name || (kind != MACHO_REGULAR && kind != MACHO_ZEROFILL && kind != MACHO_GB_ZEROFILL &&
                      kind != MACHO_TLS_DATA && kind != MACHO_TLS_BSS)) return NULL;
        section.name = name + 1;
    }
    if (!*section.name || strlen(section.name) > MACHO_SECTION_NAME_SIZE)
        return "invalid Mach-O section name";
    section.flags = (kind == MACHO_GB_ZEROFILL ? MACHO_ZEROFILL : kind) |
                    (input->flags & OBJ_SECTION_EXEC ? MACHO_INSTRUCTIONS : 0);
    for (index = 0; index < layout->sections.length; index++) {
        const MachOutput *existing = &layout->sections.data[index];
        if (existing->writable != section.writable || strcmp(existing->name, section.name)) continue;
        if (index == MACH_STUBS || index == MACH_GOT) return "input uses a reserved Mach-O linker section";
        if (existing->flags != section.flags) return "conflicting Mach-O section attributes";
        *target = index;
        return NULL;
    }
    *target = layout->sections.length;
    VECTOR_PUSH(layout->linker->arena, layout->sections, section);
    return NULL;
}

static bool section_offset(MachOutput *out, uint64_t length, uint32_t align, uint64_t *offset) {
    *offset = round_up(out->size, align);
    if (*offset > UINT32_MAX || length > UINT32_MAX - *offset) return false;
    out->size = *offset + length;
    if (out->align < align) out->align = align;
    return true;
}

static const char *merge_sections(MachLayout *layout) {
    Linker *linker = layout->linker;
    uint32_t index;
    for (index = 0; index < linker->objects.length; index++) {
        LinkObject *input = &linker->objects.data[index];
        uint32_t count = input->object.sections.length, section_index;
        for (section_index = 0; section_index < count; section_index++) {
            const ObjSection *section = &input->object.sections.data[section_index];
            bool nobits = (section->flags & OBJ_SECTION_NOBITS) != 0;
            uint64_t length = nobits ? section->nobits_size : section->data.length;
            uint32_t align = section->align, target;
            uint64_t offset;
            MachOutput *out;
            const char *error = select_section(layout, section, &target);
            if (error) return error;
            out = &layout->sections.data[target];
            if (target == MACH_TLV) {
                if (length % MACH_TLV_DESC_SIZE || align > 8) return "invalid Mach-O TLV descriptor table";
                align = 8;
            }
            if (out->flags == MACHO_INIT_POINTERS || out->flags == MACHO_TERM_POINTERS) {
                if (length % 8 || align > 8) return "invalid Mach-O initializer or terminator table";
                align = 8;
            }
            if (!section_offset(out, length, align, &offset)) return "Mach-O section is too large";
            input->section_output[section_index] = target;
            input->section_address[section_index] = offset;
            if (nobits) continue;
            buffer_zero(&out->bytes, offset - out->bytes.length);
            buffer_put(&out->bytes, section->data.data, section->data.length);
        }
    }
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *symbol = &linker->globals.data[index];
        if (symbol->kind == GSYM_COMMON &&
            !section_offset(&layout->sections.data[MACH_BSS], symbol->storage_size,
                            (uint32_t)symbol->storage_align, &symbol->address))
            return "Mach-O common storage is too large";
    }
    return NULL;
}

static bool uses_got(uint8_t kind) {
    return kind == OBJ_REL_GOT32 || kind == OBJ_REL_TLV32 ||
           kind == OBJ_REL_ARM64_GOT_PAGE || kind == OBJ_REL_ARM64_GOT_LO12 ||
           kind == OBJ_REL_ARM64_TLV_PAGE || kind == OBJ_REL_ARM64_TLV_LO12;
}

static bool uses_call_stub(uint8_t kind) {
    return kind == OBJ_REL_PLT32 || kind == OBJ_REL_ARM64_CALL26;
}

static bool rebases_image(const MachLayout *layout) {
    return layout->linker->macho_arm64 || layout->install_name != NULL;
}

static const char *collect_indirections(MachLayout *layout) {
    Linker *linker = layout->linker;
    MachOutput *got = &layout->sections.data[MACH_GOT], *stubs = &layout->sections.data[MACH_STUBS];
    uint32_t object_index;
    for (object_index = 0; object_index < linker->objects.length; object_index++) {
        LinkObject *input = &linker->objects.data[object_index];
        uint32_t section_index;
        for (section_index = 0; section_index < input->object.sections.length; section_index++) {
            const ObjSection *section = &input->object.sections.data[section_index];
            uint32_t index;
            for (index = 0; index < section->relocs.length; index++) {
                const ObjReloc *reloc = &section->relocs.data[index];
                GlobalSymbol *global;
                bool stub;
                uint32_t *slot;
                if (!uses_got(reloc->kind) && !uses_call_stub(reloc->kind)) continue;
                global = linker_symbol(linker, input, reloc->symbol);
                stub = uses_call_stub(reloc->kind) && global &&
                       (global->kind == GSYM_DYNAMIC || (global->kind == GSYM_UNDEFINED && global->weak));
                if (!uses_got(reloc->kind) && !stub) continue;
                slot = global ? &global->slots[GOT_ADDRESS] : linker_local_slot(input, reloc->symbol, GOT_ADDRESS);
                if (*slot == LINK_NO_SLOT) {
                    MachGotSlot owner = {object_index, reloc->symbol};
                    *slot = layout->got_slots.length;
                    VECTOR_PUSH(linker->arena, layout->got_slots, owner);
                    got->size += 8;
                    if (got->size > UINT32_MAX) return "Mach-O GOT is too large";
                }
                if (stub && global->dyn_plt_stub == LINK_NO_SLOT) {
                    global->dyn_plt_stub = (uint32_t)stubs->size;
                    stubs->size += layout->stub_size;
                    if (stubs->size > UINT32_MAX) return "Mach-O import stubs are too large";
                }
            }
        }
    }
    if (got->size) {
        got->align = 8;
        buffer_zero(&got->bytes, got->size);
    }
    if (stubs->size) {
        stubs->align = linker->macho_arm64 ? 4 : 1;
        buffer_zero(&stubs->bytes, stubs->size);
    }
    return NULL;
}

static uint64_t library_command_size(const char *name) {
    return round_up(MACH_DYLIB_COMMAND_SIZE + strlen(name) + 1, 8);
}

static void collect_libraries(MachLayout *layout) {
    const Linker *linker = layout->linker;
    uint32_t index;
    layout->implicit_system = true;
    layout->library_count = linker->shared_libraries.length;
    for (index = 0; index < layout->library_count; index++) {
        const char *name = linker->shared_libraries.data[index].soname;
        if (!strcmp(name, MACHO_SYSTEM)) layout->implicit_system = false;
        layout->library_commands_size += library_command_size(name);
    }
    if (layout->implicit_system) {
        layout->library_count++;
        layout->library_commands_size += library_command_size(MACHO_SYSTEM);
    }
}

static unsigned data_segment(const MachLayout *layout) { return layout->install_name ? 1 : 2; }

static unsigned segment_count(const MachLayout *layout) {
    return 2 + (layout->data_count != 0) + (layout->install_name == NULL);
}

static unsigned section_group(const MachOutput *section) {
    uint32_t type = section->flags & MACHO_SECTION_TYPE;
    if (!section->writable) return MACH_TEXT_GROUP;
    if (type == MACHO_TLS_DATA) return MACH_TLS_DATA_GROUP;
    if (type == MACHO_TLS_BSS) return MACH_TLS_BSS_GROUP;
    if (type == MACHO_ZEROFILL) return MACH_BSS_GROUP;
    return MACH_DATA_GROUP;
}

static void place_section(MachOutput *section, uint64_t base, uint64_t *cursor) {
    section->offset = round_up(*cursor, section->align);
    section->address = base + section->offset;
    *cursor = section->offset + section->size;
}

static const char *place_sections(MachLayout *layout) {
    uint32_t index, count = 0, group, end[MACH_SECTION_GROUPS];
    uint64_t cursor;
    for (group = 0; group < MACH_SECTION_GROUPS; group++) {
        for (index = 0; index < layout->sections.length; index++) {
            MachOutput *section = &layout->sections.data[index];
            if (!section->align || section_group(section) != group) continue;
            if (count == MACHO_MAX_SECTIONS) return "too many Mach-O output sections";
            layout->section_order[count++] = index;
            section->ordinal = count;
        }
        end[group] = count;
    }
    layout->text_count = end[MACH_TEXT_GROUP];
    layout->file_count = end[MACH_TLS_DATA_GROUP];
    layout->data_count = count - layout->text_count;
    layout->header_size = MACH_HEADER_SIZE + segment_count(layout) * MACH_SEGMENT_SIZE +
                          count * MACH_SECTION_SIZE + MACH_COMMON_COMMAND_SIZE + layout->library_commands_size +
                          (layout->install_name ? library_command_size(layout->install_name) : MACH_EXEC_COMMAND_SIZE);
    if (layout->linker->macho_arm64) layout->header_size += MACH_SIGNATURE_COMMAND_SIZE;
    if (end[MACH_DATA_GROUP] != end[MACH_TLS_BSS_GROUP]) {
        MachOutput *first = &layout->sections.data[layout->section_order[end[MACH_DATA_GROUP]]];
        /* A thread's template starts at the greatest alignment of its fields. */
        for (index = end[MACH_DATA_GROUP]; index < end[MACH_TLS_BSS_GROUP]; index++) {
            uint32_t align = layout->sections.data[layout->section_order[index]].align;
            if (align > first->align) first->align = align;
        }
    }
    cursor = layout->header_size;
    for (index = 0; index <= count; index++) {
        if (index == layout->text_count) layout->data_start = cursor = round_up(cursor, layout->page_size);
        if (index == layout->file_count) layout->data_end = cursor;
        if (index == end[MACH_TLS_BSS_GROUP] && end[MACH_DATA_GROUP] != index) {
            layout->tls_start = layout->sections.data[layout->section_order[end[MACH_DATA_GROUP]]].address;
            layout->tls_size = layout->base + cursor - layout->tls_start;
        }
        if (index < count)
            place_section(&layout->sections.data[layout->section_order[index]], layout->base, &cursor);
    }
    layout->data_limit = round_up(cursor, layout->page_size);
    layout->linkedit_offset = round_up(layout->data_end, layout->page_size);
    layout->linkedit_address = layout->base + layout->data_limit;
    return layout->linkedit_offset > UINT32_MAX ? "Mach-O image is too large" : NULL;
}

static uint64_t defined_address(const MachLayout *layout, const LinkObject *input, const ObjSymbol *symbol) {
    if (symbol->section == OBJ_ABS) return symbol->offset;
    return layout->sections.data[input->section_output[symbol->section]].address +
           input->section_address[symbol->section] + symbol->offset;
}

static const char *resolve_symbol(MachLayout *layout, LinkObject *input, const ObjSymbol *symbol,
                                  const GlobalSymbol *global, uint64_t *address, bool *in_image) {
    *in_image = false;
    if (global) {
        if (global->kind == GSYM_COMMON) {
            *address = layout->sections.data[MACH_BSS].address + global->address;
            *in_image = true;
            return NULL;
        }
        /* Clang uses the image header as the handle passed to __cxa_atexit. */
        if (global->kind == GSYM_UNDEFINED && !strcmp(symbol->name, "___dso_handle")) {
            *address = layout->base;
            *in_image = true;
            return NULL;
        }
        if (global->kind != GSYM_DEFINED) {
            if (global->weak) { *address = 0; return NULL; }
            return arena_printf(layout->linker->arena, "unresolved Mach-O symbol %s", symbol->name);
        }
        input = &layout->linker->objects.data[global->object_index];
        symbol = &input->object.symbols.data[global->symbol_index];
    }
    if (symbol->section == OBJ_UNDEF) return "unresolved local Mach-O symbol";
    *address = defined_address(layout, input, symbol);
    *in_image = symbol->section != OBJ_ABS;
    return NULL;
}

static void emit_uleb(Buffer *buffer, uint64_t value) {
    do {
        unsigned byte = (unsigned)value & 0x7f;
        value >>= 7;
        buffer_word(buffer, byte | (value ? 0x80 : 0), 1);
    } while (value);
}

static void emit_sleb(Buffer *buffer, int64_t value) {
    bool done;
    do {
        unsigned byte = (unsigned)value & 0x7f;
        value = (value - (int64_t)byte) / 128;
        done = value == (byte & 0x40 ? -1 : 0);
        buffer_word(buffer, byte | (done ? 0 : 0x80), 1);
    } while (!done);
}

static uint32_t dylib_ordinal(const MachLayout *layout, const GlobalSymbol *symbol) {
    return symbol->shared_library_index + (layout->implicit_system ? 2 : 1);
}

static void emit_binding(MachLayout *layout, GlobalSymbol *symbol, uint64_t address, int64_t addend) {
    Buffer *bindings = &layout->bindings;
    uint32_t ordinal = dylib_ordinal(layout, symbol);
    symbol->referenced = true;
    if (ordinal <= 15) {
        buffer_word(bindings, MACH_BIND_ORDINAL | ordinal, 1);
    } else {
        buffer_word(bindings, MACH_BIND_ORDINAL_ULEB, 1);
        emit_uleb(bindings, ordinal);
    }
    buffer_word(bindings, MACH_BIND_SYMBOL | (symbol->strong_reference ? 0 : 1), 1);
    buffer_put(bindings, symbol->name, strlen(symbol->name) + 1);
    buffer_word(bindings, MACH_BIND_TYPE_POINTER, 1);
    if (addend != layout->bind_addend) {
        buffer_word(bindings, MACH_BIND_ADDEND, 1);
        emit_sleb(bindings, addend);
        layout->bind_addend = addend;
    }
    buffer_word(bindings, MACH_BIND_SEGMENT | data_segment(layout), 1);
    emit_uleb(bindings, address - (layout->base + layout->data_start));
    buffer_word(bindings, MACH_BIND_DO, 1);
}

static void emit_rebase(MachLayout *layout, uint64_t address) {
    Buffer *rebases = &layout->rebases;
    if (!rebases->length) buffer_word(rebases, MACH_REBASE_TYPE_POINTER, 1);
    buffer_word(rebases, MACH_REBASE_SEGMENT | data_segment(layout), 1);
    emit_uleb(rebases, address - (layout->base + layout->data_start));
    buffer_word(rebases, MACH_REBASE_ONE, 1);
}

static const char *write_indirections(MachLayout *layout) {
    MachOutput *got = &layout->sections.data[MACH_GOT], *stubs = &layout->sections.data[MACH_STUBS];
    uint32_t index;
    for (index = 0; index < layout->got_slots.length; index++) {
        const MachGotSlot *slot = &layout->got_slots.data[index];
        LinkObject *input = &layout->linker->objects.data[slot->object];
        const ObjSymbol *symbol = &input->object.symbols.data[slot->symbol];
        GlobalSymbol *global = linker_symbol(layout->linker, input, slot->symbol);
        uint64_t address = got->address + 8ull * index;
        if (global && global->dyn_plt_stub != LINK_NO_SLOT) {
            uint32_t offset = global->dyn_plt_stub;
            if (layout->linker->macho_arm64) {
                const char *error = link_arm64_stub(stubs->bytes.data + offset, stubs->address + offset,
                                                        address, false);
                if (error) return error;
            } else {
                uint64_t displacement = address - (stubs->address + offset + layout->stub_size);
                if (!fits_signed_field(displacement, 32)) return "Mach-O import stub is out of GOT range";
                put_word(stubs->bytes.data + offset, 0x25ff, 2); /* jmp *displacement(%rip) */
                put_word(stubs->bytes.data + offset + 2, displacement, 4);
            }
        }
        if (global && global->kind == GSYM_DYNAMIC) {
            emit_binding(layout, global, address, 0);
        } else {
            uint64_t value;
            bool in_image;
            const char *error = resolve_symbol(layout, input, symbol, global, &value, &in_image);
            if (error) return error;
            put_word(got->bytes.data + 8ull * index, value, 8);
            if (rebases_image(layout) && in_image) emit_rebase(layout, address);
        }
    }
    return NULL;
}

static const char *apply_relocations(MachLayout *layout) {
    MachOutput *got = &layout->sections.data[MACH_GOT];
    uint32_t object_index;
    for (object_index = 0; object_index < layout->linker->objects.length; object_index++) {
        LinkObject *input = &layout->linker->objects.data[object_index];
        uint32_t section_index;
        for (section_index = 0; section_index < input->object.sections.length; section_index++) {
            const ObjSection *section = &input->object.sections.data[section_index];
            MachOutput *out = &layout->sections.data[input->section_output[section_index]];
            uint32_t index;
            for (index = 0; index < section->relocs.length; index++) {
                const ObjReloc *reloc = &section->relocs.data[index];
                const ObjSymbol *symbol = &input->object.symbols.data[reloc->symbol];
                GlobalSymbol *global = linker_symbol(layout->linker, input, reloc->symbol);
                uint64_t offset = input->section_address[section_index] + reloc->offset;
                uint64_t address = 0, value;
                unsigned width = reloc->kind == OBJ_REL_ABS64 ? 8 : 4;
                bool in_image = true;
                bool writable = out->writable && !(section->flags & OBJ_SECTION_NOBITS);
                bool tls_offset = width == 8 && out == &layout->sections.data[MACH_TLV] &&
                                  offset % MACH_TLV_DESC_SIZE == MACH_TLV_DESC_OFFSET;
                if (uses_call_stub(reloc->kind) && global && global->dyn_plt_stub != LINK_NO_SLOT) {
                    if (reloc->addend != (layout->linker->macho_arm64 ? 0 : -4))
                        return "Mach-O stub branch has an unsupported addend";
                    address = layout->sections.data[MACH_STUBS].address + global->dyn_plt_stub;
                } else if (uses_got(reloc->kind)) {
                    uint32_t slot = global ? global->slots[GOT_ADDRESS]
                                           : input->local_slots[GOT_ADDRESS][reloc->symbol];
                    address = got->address + 8ull * slot;
                } else if (global && global->kind == GSYM_DYNAMIC) {
                    if (reloc->kind == OBJ_REL_ABS64 && !tls_offset && writable) {
                        emit_binding(layout, global, out->address + offset, reloc->addend);
                        put_word(out->bytes.data + offset, 0, width);
                        continue;
                    } else {
                        return "unsupported Mach-O relocation to an imported symbol";
                    }
                } else {
                    const char *error = resolve_symbol(layout, input, symbol, global, &address, &in_image);
                    if (error) return error;
                }
                value = address + (uint64_t)reloc->addend;
                if (tls_offset) {
                    if (value < layout->tls_start || value - layout->tls_start >= layout->tls_size)
                        return "Mach-O TLV descriptor points outside its TLS template";
                    value -= layout->tls_start;
                } else if (layout->linker->macho_arm64 && reloc->kind != OBJ_REL_ABS64 &&
                           reloc->kind != OBJ_REL_ABS32) {
                    ObjReloc instruction = *reloc;
                    const char *error;
                    if (!in_image) return "Mach-O ARM64 instruction relocation needs an image symbol";
                    if (instruction.kind == OBJ_REL_ARM64_TLV_PAGE) instruction.kind = OBJ_REL_ARM64_GOT_PAGE;
                    if (instruction.kind == OBJ_REL_ARM64_TLV_LO12) instruction.kind = OBJ_REL_ARM64_GOT_LO12;
                    error = link_arm64_relocate(&out->bytes, (size_t)offset, &instruction,
                                                uses_got(reloc->kind) ? address : value, out->address + offset, false);
                    if (error) return error;
                    continue;
                } else if (reloc->kind == OBJ_REL_PC32 || uses_call_stub(reloc->kind) || uses_got(reloc->kind)) {
                    if (layout->install_name && !in_image) return "Mach-O dylib PC-relative reference needs an image symbol";
                    value -= out->address + offset;
                    if (!fits_signed_field(value, 32)) return "Mach-O PC-relative relocation exceeds 32 bits";
                } else if (rebases_image(layout) && in_image) {
                    if (reloc->kind != OBJ_REL_ABS64 || !writable)
                        return "Mach-O rebasing requires a writable 64-bit pointer";
                    emit_rebase(layout, out->address + offset);
                } else if (reloc->kind == OBJ_REL_ABS32 && value > UINT32_MAX) {
                    return "Mach-O absolute relocation exceeds 32 bits";
                }
                put_word(out->bytes.data + offset, value, width);
            }
        }
    }
    return NULL;
}

static void emit_name(Buffer *image, const char *name) {
    size_t length = strlen(name);
    buffer_put(image, name, length);
    buffer_zero(image, MACHO_SECTION_NAME_SIZE - length);
}

static void emit_section(Buffer *image, const MachOutput *section) {
    uint32_t kind = section->flags & MACHO_SECTION_TYPE;
    emit_name(image, section->name);
    emit_name(image, section->writable ? "__DATA" : "__TEXT");
    buffer_word(image, section->address, 8);
    buffer_word(image, section->size, 8);
    buffer_word(image, kind == MACHO_ZEROFILL || kind == MACHO_TLS_BSS ? 0 : section->offset, 4);
    buffer_word(image, alignment_power(section->align), 4);
    buffer_zero(image, 8); /* relocations */
    buffer_word(image, section->flags, 4);
    buffer_zero(image, 12); /* reserved */
}

static void emit_segment(Buffer *image, const char *name, uint64_t address, uint64_t memory_size,
                         uint64_t offset, uint64_t file_size, uint32_t protection, uint32_t count) {
    buffer_word(image, 0x19, 4); /* LC_SEGMENT_64 */
    buffer_word(image, MACH_SEGMENT_SIZE + MACH_SECTION_SIZE * count, 4);
    emit_name(image, name);
    buffer_word(image, address, 8);
    buffer_word(image, memory_size, 8);
    buffer_word(image, offset, 8);
    buffer_word(image, file_size, 8);
    buffer_word(image, protection, 4);
    buffer_word(image, protection, 4);
    buffer_word(image, count, 4);
    buffer_word(image, 0, 4);
}

static void emit_symbol(MachTables *tables, const char *name, unsigned type, unsigned section,
                        unsigned description, uint64_t address) {
    buffer_word(&tables->symbols, tables->strings.length, 4);
    buffer_word(&tables->symbols, type, 1);
    buffer_word(&tables->symbols, section, 1);
    buffer_word(&tables->symbols, description, 2);
    buffer_word(&tables->symbols, address, 8);
    buffer_put(&tables->strings, name, strlen(name) + 1);
}

static int compare_exports(const void *left, const void *right) {
    return strcmp(((const MachExport *)left)->name, ((const MachExport *)right)->name);
}

static unsigned terminal_size(const MachExport *entry, size_t prefix) {
    unsigned size = 2; /* Flags and the first address byte. */
    uint64_t address = entry->address;
    if (entry->name[prefix]) return 0;
    while ((address >>= 7) != 0) size++;
    return size;
}

static const char *write_export_trie(MachTables *tables, Arena *arena) {
    VECTOR(MachExportNode) nodes = {0};
    MachExportNode root = {.end_export = tables->exports.length};
    const MachExport *exports = tables->exports.data;
    Buffer *trie = &tables->export_trie;
    uint64_t offset = 0;
    uint32_t index;
    if (!root.end_export) return NULL;
    qsort(tables->exports.data, root.end_export, sizeof *exports, compare_exports);
    VECTOR_PUSH(arena, nodes, root);

    /* Reserve space for each node's canonical child offsets before writing
     * the trie. Offsets fit in five ULEB bytes; unused space is padding. */
    for (index = 0; index < nodes.length; index++) {
        MachExportNode node = nodes.data[index];
        unsigned terminal = terminal_size(&exports[node.first_export], node.prefix);
        uint32_t first = node.first_export + (terminal != 0);
        node.offset = offset;
        node.first_child = nodes.length;
        offset += 2 + terminal;
        while (first < node.end_export) {
            const char *name = exports[first].name;
            uint32_t end = first + 1;
            size_t prefix = node.prefix + 1;
            MachExportNode child = {0};
            while (end < node.end_export && exports[end].name[node.prefix] == name[node.prefix]) end++;
            while (name[prefix] && name[prefix] == exports[end - 1].name[prefix]) prefix++;
            child.first_export = first;
            child.end_export = end;
            child.prefix = prefix;
            VECTOR_PUSH(arena, nodes, child);
            offset += prefix - node.prefix + 6; /* Edge terminator and reserved offset. */
            first = end;
        }
        node.end_child = nodes.length;
        nodes.data[index] = node;
        if (offset > UINT32_MAX) return "Mach-O export trie is too large";
    }

    for (index = 0; index < nodes.length; index++) {
        const MachExportNode *node = &nodes.data[index];
        const MachExport *entry = &exports[node->first_export];
        unsigned terminal = terminal_size(entry, node->prefix);
        uint32_t child_index;
        buffer_zero(trie, node->offset - trie->length);
        emit_uleb(trie, terminal);
        if (terminal) {
            emit_uleb(trie, entry->flags);
            emit_uleb(trie, entry->address);
        }
        buffer_word(trie, node->end_child - node->first_child, 1);
        for (child_index = node->first_child; child_index < node->end_child; child_index++) {
            const MachExportNode *child = &nodes.data[child_index];
            buffer_put(trie, exports[child->first_export].name + node->prefix, child->prefix - node->prefix);
            buffer_zero(trie, 1);
            emit_uleb(trie, child->offset);
        }
    }
    return NULL;
}

static void emit_symbols(const MachLayout *layout, MachTables *tables) {
    uint32_t index;
    buffer_zero(&tables->strings, 1);
    for (index = 0; index < layout->linker->globals.length; index++) {
        const GlobalSymbol *global = &layout->linker->globals.data[index];
        uint64_t address;
        unsigned ordinal, flags = global->weak ? MACH_EXPORT_WEAK : 0;
        if (global->kind == GSYM_COMMON) {
            ordinal = layout->sections.data[MACH_BSS].ordinal;
            address = layout->sections.data[MACH_BSS].address + global->address;
        } else if (global->kind == GSYM_DEFINED) {
            const LinkObject *input = &layout->linker->objects.data[global->object_index];
            const ObjSymbol *symbol = &input->object.symbols.data[global->symbol_index];
            if (layout->install_name && (symbol->flags & OBJ_SYMBOL_HIDDEN)) continue;
            address = defined_address(layout, input, symbol);
            if (symbol->section == OBJ_ABS) {
                ordinal = 0;
                flags |= MACH_EXPORT_ABSOLUTE;
            } else {
                uint32_t section = input->section_output[symbol->section];
                ordinal = layout->sections.data[section].ordinal;
                if (section == MACH_TLV) flags |= MACH_EXPORT_THREAD_LOCAL;
            }
        } else {
            continue;
        }
        /* N_EXT | N_SECT or N_ABS. */
        emit_symbol(tables, global->name, ordinal ? 0x0f : 0x03, ordinal, global->weak ? 0x80 : 0, address);
        tables->definitions++;
        tables->weak_definitions |= global->weak;
        if (layout->install_name) {
            MachExport entry = {global->name, ordinal ? address - layout->base : address, (uint8_t)flags};
            VECTOR_PUSH(layout->linker->arena, tables->exports, entry);
        }
    }
    for (index = 0; index < layout->linker->globals.length; index++) {
        const GlobalSymbol *global = &layout->linker->globals.data[index];
        unsigned description;
        if (global->kind != GSYM_DYNAMIC || !global->referenced) continue;
        description = (dylib_ordinal(layout, global) << 8) | (global->strong_reference ? 0 : 0x40);
        emit_symbol(tables, global->name, 1, 0, description, 0); /* N_EXT | N_UNDF */
    }
}

static void emit_library(Buffer *image, unsigned command, const char *name, uint32_t current, uint32_t compatibility) {
    uint64_t size = library_command_size(name);
    size_t length = strlen(name) + 1;
    buffer_word(image, command, 4);
    buffer_word(image, size, 4);
    buffer_word(image, MACH_DYLIB_COMMAND_SIZE, 4);
    buffer_word(image, 2, 4); /* Timestamp. */
    buffer_word(image, current, 4);
    buffer_word(image, compatibility, 4);
    buffer_put(image, name, length);
    buffer_zero(image, size - MACH_DYLIB_COMMAND_SIZE - length);
}

static void emit_data_reference(Buffer *image, uint64_t offset, size_t length) {
    buffer_word(image, length ? offset : 0, 4);
    buffer_word(image, length, 4);
}

static void write_uuid(Buffer *image, size_t offset) {
    /* FNV-1a 128 over the image with the UUID field zeroed. */
    uint64_t high = UINT64_C(0x6c62272e07bb0142), low = UINT64_C(0x62b821756295c58d);
    char *uuid = image->data + offset;
    size_t index;
    for (index = 0; index < image->length; index++) {
        uint64_t bottom, top;
        low ^= (uint8_t)image->data[index];
        bottom = (uint32_t)low * UINT64_C(315);
        top = (low >> 32) * UINT64_C(315) + (bottom >> 32);
        high = high * UINT64_C(315) + (low << 24) + (top >> 32);
        low = (top << 32) | (uint32_t)bottom;
    }
    put_word(uuid, low, 8);
    put_word(uuid + 8, high, 8);
    uuid[6] = (char)(((uint8_t)uuid[6] & 15) | 0x80); /* Version 8, content-derived. */
    uuid[8] = (char)(((uint8_t)uuid[8] & 63) | 0x80); /* RFC UUID variant. */
}

static void emit_link_commands(Buffer *image, const MachLayout *layout, uint64_t entry,
                               const MachTables *tables) {
    size_t count = tables->symbols.length / 16;
    uint32_t index;
    buffer_word(image, MACHO_DYLD_INFO, 4);
    buffer_word(image, 48, 4);
    emit_data_reference(image, layout->linkedit_offset, layout->rebases.length);
    emit_data_reference(image, tables->bind_offset, layout->bindings.length);
    buffer_zero(image, 16); /* Weak and lazy bindings. */
    emit_data_reference(image, tables->export_offset, tables->export_trie.length);

    buffer_word(image, 2, 4); /* LC_SYMTAB */
    buffer_word(image, 24, 4);
    buffer_word(image, tables->symbol_offset, 4);
    buffer_word(image, count, 4);
    buffer_word(image, tables->symbol_offset + tables->symbols.length, 4);
    buffer_word(image, tables->strings.length, 4);
    buffer_word(image, 0xb, 4); /* LC_DYSYMTAB */
    buffer_word(image, 80, 4);
    buffer_zero(image, 12);
    buffer_word(image, tables->definitions, 4);
    buffer_word(image, tables->definitions, 4);
    buffer_word(image, count - tables->definitions, 4);
    buffer_zero(image, 48);

    if (layout->install_name) {
        emit_library(image, 0xd /* LC_ID_DYLIB */, layout->install_name, 0x10000, 0x10000);
    } else {
        buffer_word(image, 0xe, 4); /* LC_LOAD_DYLINKER */
        buffer_word(image, 32, 4);
        buffer_word(image, 12, 4);
        buffer_put(image, "/usr/lib/dyld", sizeof "/usr/lib/dyld");
        buffer_zero(image, 32 - 12 - sizeof "/usr/lib/dyld");
        buffer_word(image, MACHO_MAIN, 4);
        buffer_word(image, 24, 4);
        buffer_word(image, entry - layout->base, 8);
        buffer_word(image, 0, 8); /* Default stack size. */
    }
    buffer_word(image, 0x32, 4); /* LC_BUILD_VERSION */
    buffer_word(image, 24, 4);
    buffer_word(image, 1, 4); /* macOS */
    buffer_word(image, 0x000d0000, 4); /* macOS 13.0 */
    buffer_word(image, 0x000d0000, 4);
    buffer_word(image, 0, 4);
    if (layout->implicit_system) emit_library(image, 0xc /* LC_LOAD_DYLIB */, MACHO_SYSTEM, 0x10000, 0x10000);
    for (index = 0; index < layout->linker->shared_libraries.length; index++) {
        const SharedLibrary *library = &layout->linker->shared_libraries.data[index];
        emit_library(image, 0xc /* LC_LOAD_DYLIB */, library->soname, library->current_version,
                     library->compatibility_version);
    }
}

static const char *write_image(const MachLayout *layout, uint64_t entry, char **output, size_t *length) {
    Buffer image = {0};
    MachTables tables = {0};
    uint32_t index;
    uint64_t linkedit_size, signature_offset = 0, signature_size = 0;
    bool arm64 = layout->linker->macho_arm64;
    size_t uuid_offset;
    const char *error = NULL;
    emit_symbols(layout, &tables);
    if (layout->install_name) error = write_export_trie(&tables, layout->linker->arena);
    /* Apple ld expects each LINKEDIT payload at word alignment. */
    tables.bind_offset = round_up(layout->linkedit_offset + layout->rebases.length, 8);
    tables.export_offset = round_up(tables.bind_offset + layout->bindings.length, 8);
    tables.symbol_offset = round_up(tables.export_offset + tables.export_trie.length, 8);
    linkedit_size = tables.symbol_offset - layout->linkedit_offset + tables.symbols.length + tables.strings.length;
    if (arm64) {
        signature_offset = round_up(layout->linkedit_offset + linkedit_size, 16);
        signature_size = macho_signature_size(signature_offset);
        linkedit_size = signature_offset + signature_size - layout->linkedit_offset;
    }
    if (!error && linkedit_size > UINT32_MAX - layout->linkedit_offset) error = "Mach-O image is too large";
    if (error) goto done;

    buffer_word(&image, MACHO_MAGIC64, 4);
    buffer_word(&image, arm64 ? MACHO_CPU_ARM64 : MACHO_CPU_X86_64, 4);
    buffer_word(&image, arm64 ? 0 : 3, 4); /* CPU_SUBTYPE_*_ALL */
    buffer_word(&image, layout->install_name ? 6 : 2, 4); /* MH_DYLIB or MH_EXECUTE */
    buffer_word(&image, segment_count(layout) + MACH_COMMON_COMMANDS + layout->library_count +
                      (layout->install_name ? 1 : 2) + (arm64 ? 1 : 0), 4);
    buffer_word(&image, layout->header_size - MACH_HEADER_SIZE, 4);
    /* MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL, with TLV descriptors if present. */
    buffer_word(&image, 0x85 | (layout->sections.data[MACH_TLV].ordinal ? MACH_HAS_TLV_DESCRIPTORS : 0) |
                          (arm64 && !layout->install_name ? 0x200000 : 0) | /* MH_PIE */
                          (tables.weak_definitions ? MACH_WEAK_DEFINES : 0), 4);
    buffer_word(&image, 0, 4);

    if (!layout->install_name) emit_segment(&image, "__PAGEZERO", 0, layout->base, 0, 0, 0, 0);
    emit_segment(&image, "__TEXT", layout->base, layout->data_start, 0, layout->data_start, 5, layout->text_count);
    for (index = 0; index < layout->text_count; index++)
        emit_section(&image, &layout->sections.data[layout->section_order[index]]);
    if (layout->data_count) {
        emit_segment(&image, "__DATA", layout->base + layout->data_start, layout->data_limit - layout->data_start,
                     layout->data_start, layout->data_end - layout->data_start, 3, layout->data_count);
        for (; index < layout->text_count + layout->data_count; index++)
            emit_section(&image, &layout->sections.data[layout->section_order[index]]);
    }
    emit_segment(&image, "__LINKEDIT", layout->linkedit_address, round_up(linkedit_size, layout->page_size),
                 layout->linkedit_offset, linkedit_size, 1, 0);
    buffer_word(&image, 0x1b, 4); /* LC_UUID */
    buffer_word(&image, 24, 4);
    uuid_offset = image.length;
    buffer_zero(&image, 16);
    emit_link_commands(&image, layout, entry, &tables);
    if (arm64) {
        buffer_word(&image, 0x1d, 4); /* LC_CODE_SIGNATURE */
        buffer_word(&image, MACH_SIGNATURE_COMMAND_SIZE, 4);
        emit_data_reference(&image, signature_offset, (size_t)signature_size);
    }

    for (index = 0; index < layout->file_count; index++) {
        const MachOutput *section = &layout->sections.data[layout->section_order[index]];
        buffer_zero(&image, section->offset - image.length);
        buffer_put(&image, section->bytes.data, section->bytes.length);
    }
    buffer_zero(&image, layout->linkedit_offset - image.length);
    buffer_put(&image, layout->rebases.data, layout->rebases.length);
    buffer_zero(&image, tables.bind_offset - image.length);
    buffer_put(&image, layout->bindings.data, layout->bindings.length);
    buffer_zero(&image, tables.export_offset - image.length);
    buffer_put(&image, tables.export_trie.data, tables.export_trie.length);
    buffer_zero(&image, tables.symbol_offset - image.length);
    buffer_put(&image, tables.symbols.data, tables.symbols.length);
    buffer_put(&image, tables.strings.data, tables.strings.length);
    write_uuid(&image, uuid_offset);
    if (arm64) {
        buffer_zero(&image, signature_offset - image.length);
        macho_sign(&image, layout->data_start, !layout->install_name);
    }
    *output = image.data;
    *length = image.length;
done:
    free(tables.symbols.data);
    free(tables.strings.data);
    free(tables.export_trie.data);
    return error;
}

static const char *layout_image(Linker *linker, const char *entry_symbol, const char *install_name,
                                char **output, size_t *output_length) {
    MachLayout layout = {0};
    const GlobalSymbol *entry = NULL;
    const char *error;
    uint32_t index;
    uint64_t address;

    error = linker_resolve_image(linker, entry_symbol);
    if (error) return error;
    if (entry_symbol) entry = linker_lookup(linker, entry_symbol);

    layout.linker = linker;
    layout.install_name = install_name;
    layout.base = install_name ? 0 : MACHO_BASE;
    layout.page_size = linker->macho_arm64 ? 16384 : 4096;
    layout.stub_size = linker->macho_arm64 ? 12 : 6;
    collect_libraries(&layout);
    if (layout.library_count > MACH_MAX_DYLIBS) return "too many Mach-O dylib dependencies";
    for (index = 0; index < MACH_STANDARD_SECTIONS; index++)
        VECTOR_PUSH(linker->arena, layout.sections, standard_sections[index]);
    error = merge_sections(&layout);
    if (!error) error = collect_indirections(&layout);
    if (!error) error = place_sections(&layout);
    if (!error) error = write_indirections(&layout);
    if (!error) error = apply_relocations(&layout);
    if (!error) {
        address = 0;
        if (entry) {
            LinkObject *input = &linker->objects.data[entry->object_index];
            address = defined_address(&layout, input, &input->object.symbols.data[entry->symbol_index]);
        }
        if (layout.bindings.length) buffer_zero(&layout.bindings, 1); /* BIND_OPCODE_DONE */
        if (layout.rebases.length) buffer_zero(&layout.rebases, 1); /* REBASE_OPCODE_DONE */
        error = write_image(&layout, address, output, output_length);
    }
    for (index = 0; index < layout.sections.length; index++) free(layout.sections.data[index].bytes.data);
    free(layout.bindings.data);
    free(layout.rebases.data);
    return error;
}

const char *macho_linker_layout(Linker *linker, const char *entry_symbol, char **output, size_t *output_length) {
    if (!entry_symbol || !*entry_symbol) return "a Mach-O executable needs an entry symbol";
    return layout_image(linker, entry_symbol, NULL, output, output_length);
}

const char *macho_linker_layout_shared(Linker *linker, const char *file_name, char **output, size_t *output_length) {
    if (!file_name || !*file_name) return "a Mach-O dylib needs a file name";
    const char *install_name = arena_concat(linker->arena, "@loader_path/", file_name);
    return layout_image(linker, NULL, install_name, output, output_length);
}
