/* The object model shared by the ELF, COFF and Mach-O writers. */
#include <stdlib.h>
#include <string.h>

#include "object.h"

const char *object_read(Object *object, IrTarget target, const char *data, size_t length, ObjectReadMode mode) {
    bool symbols_only = mode != OBJECT_FULL;
    if (ir_target_is_windows(target)) return coff_read(object, target, data, length, symbols_only);
    if (ir_target_is_macos(target)) return macho_read(object, ir_target_is_arm64(target), data, length, symbols_only);
    return elf_read(object, target, data, length, mode);
}

char *object_write(const Object *object, IrTarget target, size_t *length) {
    if (ir_target_is_windows(target)) return coff_write(object, target, length);
    if (ir_target_is_macos(target)) return macho_write(object, ir_target_is_arm64(target), length);
    return elf_write(object, target, length);
}

void object_init(Object *object, Arena *arena) {
    memset(object, 0, sizeof *object);
    object->arena = arena;
}

/* The arena owns everything except the growable section buffers. */
void object_free(Object *object) {
    uint32_t index;
    for (index = 0; index < object->sections.length; index++)
        free(object->sections.data[index].data.data);
}

ObjSection *object_section(Object *object, const char *name, uint32_t flags) {
    Map *names = &object->section_names;
    uint32_t count = object->sections.length;
    /* Most modules fit in the initial vector. Index larger ones on demand. */
    if (count < VECTOR_INITIAL_CAPACITY) {
        for (uint32_t index = 0; index < count; index++)
            if (!strcmp(object->sections.data[index].name, name)) return &object->sections.data[index];
    } else {
        if (!names->capacity) {
            for (uint32_t index = count; index > 0; index--)
                map_name(object->arena, names, object->sections.data[index - 1].name)->value = index;
        }
        MapSlot *slot = map_name(object->arena, names, name);
        if (slot->value) return &object->sections.data[slot->value - 1];
        slot->value = count + 1;
    }
    ObjSection section = {.name = name, .flags = flags, .align = 1};
    VECTOR_PUSH(object->arena, object->sections, section);
    return &object->sections.data[count];
}

uint32_t object_label(Object *object, const char *name, uint32_t section, uint64_t offset) {
    ObjSymbol symbol = {.name = name, .section = section, .offset = offset};
    VECTOR_PUSH(object->arena, object->symbols, symbol);
    return object->symbols.length - 1;
}

uint32_t object_symbol(Object *object, const char *name) {
    MapSlot *slot = map_name(object->arena, &object->symbol_names, name);
    if (!slot->value) slot->value = object_label(object, name, OBJ_UNDEF, 0) + 1;
    return slot->value - 1;
}

void object_define(Object *object, uint32_t symbol, uint32_t section, uint64_t offset,
                   uint32_t flags) {
    object->symbols.data[symbol].section = section;
    object->symbols.data[symbol].offset = offset;
    object->symbols.data[symbol].flags |= flags;
}

void object_reloc(ObjSection *section, Arena *arena, uint32_t symbol, uint8_t kind,
                  int64_t addend) {
    ObjReloc reloc;
    reloc.offset = (uint32_t)section->data.length;
    reloc.symbol = symbol;
    reloc.kind = kind;
    reloc.addend = addend;
    VECTOR_PUSH(arena, section->relocs, reloc);
}
