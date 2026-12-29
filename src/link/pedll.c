/* Read named exports from an existing x86-64 PE DLL. */
#include <string.h>

#include "object/bytes.h"
#include "pelink.h"

typedef struct {
    const char *data, *sections;
    size_t length;
    uint32_t header_size, section_count;
} PeDllImage;

static const char *rva_bytes(const PeDllImage *image, uint32_t rva, uint64_t width, size_t *available) {
    uint32_t index;
    if (rva < image->header_size && bytes_fit(image->header_size, rva, width)) {
        if (available) *available = image->header_size - rva;
        return image->data + rva;
    }
    for (index = 0; index < image->section_count; index++) {
        const char *section = image->sections + index * 40;
        uint32_t address = read_u32(section + 12), memory_size = read_u32(section + 8);
        uint32_t file_size = read_u32(section + 16), file_start = read_u32(section + 20);
        uint64_t displacement, offset, remaining;
        if (rva < address) continue;
        displacement = (uint64_t)rva - address;
        if (memory_size && file_size > memory_size) file_size = memory_size;
        if (!bytes_fit(file_size, displacement, width)) continue;
        offset = file_start + displacement;
        if (!bytes_fit(image->length, offset, width)) return NULL;
        remaining = file_size - displacement;
        if (available) *available = (size_t)(remaining < image->length - offset ? remaining : image->length - offset);
        return image->data + offset;
    }
    return NULL;
}

const char *pe_read_dll_exports(Map *exports, Arena *arena, const char *data, size_t length, bool pe32, bool arm64) {
    PeDllImage image = {0};
    const char *header, *optional, *directory, *functions, *names, *ordinals;
    uint64_t offset;
    uint32_t optional_size, export_rva, export_size, function_count, name_count, index;
    uint32_t directory_offset = pe32 ? 96 : 112;

    if (length < 64 || memcmp(data, "MZ", 2)) return "not a PE DLL";
    offset = read_u32(data + 60);
    if (!bytes_fit(length, offset, 24)) return "truncated PE DLL header";
    header = data + offset;
    if (memcmp(header, "PE\0\0", 4) || read_u16(header + 4) != (pe32 ? 0x014c : arm64 ? 0xaa64 : 0x8664) ||
        !(read_u16(header + 22) & 0x2000))
        return pe32 ? "not an i386 PE DLL" : arm64 ? "not an ARM64 PE DLL" : "not an x86-64 PE DLL";
    optional_size = read_u16(header + 20);
    if (optional_size < directory_offset || !bytes_fit(length, offset + 24, optional_size))
        return "invalid PE DLL optional header";
    optional = header + 24;
    if (read_u16(optional) != (pe32 ? 0x10b : 0x20b)) return "invalid PE DLL optional header magic";

    image.data = data;
    image.length = length;
    image.section_count = read_u16(header + 6);
    image.header_size = read_u32(optional + 60);
    offset += 24 + optional_size;
    if (!bytes_fit(image.header_size, offset, (uint64_t)image.section_count * 40) || image.header_size > length)
        return "truncated PE DLL section headers";
    image.sections = data + offset;

    if (!read_u32(optional + directory_offset - 4)) return NULL;
    if (optional_size < directory_offset + 8) return "truncated PE DLL export directory entry";
    export_rva = read_u32(optional + directory_offset);
    export_size = read_u32(optional + directory_offset + 4);
    if (!export_rva && !export_size) return NULL;
    if (!export_rva || export_size < 40 || !(directory = rva_bytes(&image, export_rva, 40, NULL)))
        return "invalid PE DLL export directory";
    function_count = read_u32(directory + 20);
    name_count = read_u32(directory + 24);
    if (!name_count) return NULL;
    functions = rva_bytes(&image, read_u32(directory + 28), (uint64_t)function_count * 4, NULL);
    names = rva_bytes(&image, read_u32(directory + 32), (uint64_t)name_count * 4, NULL);
    ordinals = rva_bytes(&image, read_u32(directory + 36), (uint64_t)name_count * 2, NULL);
    if (!functions || !names || !ordinals) return "truncated PE DLL export table";
    for (index = 0; index < name_count; index++) {
        uint16_t ordinal = read_u16(ordinals + (size_t)index * 2);
        uint32_t name_rva = read_u32(names + (size_t)index * 4);
        const char *name, *end;
        size_t available = 0, name_length;
        if (ordinal >= function_count) return "invalid PE DLL export ordinal";
        if (!read_u32(functions + (size_t)ordinal * 4)) continue;
        name = name_rva ? rva_bytes(&image, name_rva, 1, &available) : NULL;
        if (!name || !(end = memchr(name, 0, available)) || end == name) return "invalid PE DLL export name";
        name_length = (size_t)(end - name);
        if (!map_get(exports, name, name_length)) {
            name = arena_strndup(arena, name, name_length);
            map_put(arena, exports, name, name_length, index < UINT16_MAX ? index + 1 : 1);
        }
    }
    return NULL;
}
