/* COFF relocations carry their addends in the section bytes. Patch those
 * fields in the output image so the original object can be emitted again. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bytes.h"
#include "object.h"

enum {
    IMAGE_FILE_MACHINE_I386 = 0x014c,
    IMAGE_FILE_MACHINE_AMD64 = 0x8664,
    IMAGE_FILE_MACHINE_ARM64 = 0xaa64,
    IMAGE_SCN_CNT_CODE = 0x00000020,
    IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040,
    IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080,
    IMAGE_SCN_LNK_INFO = 0x00000200,
    IMAGE_SCN_LNK_REMOVE = 0x00000800,
    IMAGE_SCN_LNK_COMDAT = 0x00001000,
    IMAGE_SCN_LNK_NRELOC_OVFL = 0x01000000,
    IMAGE_SCN_ALIGN_SHIFT = 20,
    IMAGE_SCN_MEM_EXECUTE = 0x20000000,
    IMAGE_SCN_MEM_READ = 0x40000000,
    IMAGE_REL_AMD64_ADDR64 = 0x0001,
    IMAGE_REL_AMD64_ADDR32NB = 0x0003,
    IMAGE_REL_AMD64_REL32 = 0x0004,
    IMAGE_REL_AMD64_SECREL = 0x000b,
    IMAGE_REL_I386_DIR32 = 0x0006,
    IMAGE_REL_I386_DIR32NB = 0x0007,
    IMAGE_REL_I386_SECREL = 0x000b,
    IMAGE_REL_I386_REL32 = 0x0014,
    IMAGE_REL_ARM64_ADDR32 = 1, IMAGE_REL_ARM64_ADDR32NB = 2,
    IMAGE_REL_ARM64_BRANCH26 = 3, IMAGE_REL_ARM64_PAGEBASE_REL21 = 4,
    IMAGE_REL_ARM64_REL21 = 5, IMAGE_REL_ARM64_PAGEOFFSET_12A = 6, IMAGE_REL_ARM64_PAGEOFFSET_12L = 7,
    IMAGE_REL_ARM64_SECREL = 8, IMAGE_REL_ARM64_SECREL_LOW12A = 9, IMAGE_REL_ARM64_SECREL_HIGH12A = 10,
    IMAGE_REL_ARM64_ADDR64 = 14,
    IMAGE_REL_ARM64_BRANCH19 = 15, IMAGE_REL_ARM64_BRANCH14 = 16, IMAGE_REL_ARM64_REL32 = 17,
    IMAGE_SYM_CLASS_EXTERNAL = 2,
    IMAGE_SYM_CLASS_STATIC = 3,
    IMAGE_SYM_DTYPE_FUNCTION = 2,
    IMAGE_WEAK_EXTERN_SEARCH_NOLIBRARY = 1,
    IMAGE_WEAK_EXTERN_SEARCH_LIBRARY = 2,
    IMAGE_WEAK_EXTERN_SEARCH_ALIAS = 3
};
/* Outside the enum: its own top bit doesn't fit an int, which every other
 * member here is implicitly typed as. */
#define IMAGE_SCN_MEM_WRITE 0x80000000u

static uint8_t reloc_type(uint8_t kind, uint16_t machine) {
    if (machine == IMAGE_FILE_MACHINE_I386) {
        switch (kind) {
        case OBJ_REL_ABS32: return IMAGE_REL_I386_DIR32;
        case OBJ_REL_ADDR32NB: return IMAGE_REL_I386_DIR32NB;
        case OBJ_REL_SECREL32: return IMAGE_REL_I386_SECREL;
        case OBJ_REL_PC32: return IMAGE_REL_I386_REL32;
        default: return 0;
        }
    }
    if (machine == IMAGE_FILE_MACHINE_ARM64) {
        switch (kind) {
        case OBJ_REL_ABS32: return IMAGE_REL_ARM64_ADDR32;
        case OBJ_REL_ADDR32NB: return IMAGE_REL_ARM64_ADDR32NB;
        case OBJ_REL_ARM64_CALL26: case OBJ_REL_ARM64_JUMP26: return IMAGE_REL_ARM64_BRANCH26;
        case OBJ_REL_ARM64_ADRP: return IMAGE_REL_ARM64_PAGEBASE_REL21;
        case OBJ_REL_ARM64_ADR21: return IMAGE_REL_ARM64_REL21;
        case OBJ_REL_ARM64_LO12: return IMAGE_REL_ARM64_PAGEOFFSET_12A;
        case OBJ_REL_ARM64_LO12_16: case OBJ_REL_ARM64_LO12_32:
        case OBJ_REL_ARM64_LO12_64: case OBJ_REL_ARM64_LO12_128: return IMAGE_REL_ARM64_PAGEOFFSET_12L;
        case OBJ_REL_SECREL32: return IMAGE_REL_ARM64_SECREL;
        case OBJ_REL_ARM64_TLS_LE_HI12: return IMAGE_REL_ARM64_SECREL_HIGH12A;
        case OBJ_REL_ARM64_TLS_LE_LO12_NC: return IMAGE_REL_ARM64_SECREL_LOW12A;
        case OBJ_REL_ABS64: return IMAGE_REL_ARM64_ADDR64;
        case OBJ_REL_ARM64_BRANCH19: return IMAGE_REL_ARM64_BRANCH19;
        case OBJ_REL_ARM64_BRANCH14: return IMAGE_REL_ARM64_BRANCH14;
        case OBJ_REL_PC32: return IMAGE_REL_ARM64_REL32;
        default: return 0;
        }
    }
    switch (kind) {
    case OBJ_REL_SECREL32: return IMAGE_REL_AMD64_SECREL;
    case OBJ_REL_ABS64: return IMAGE_REL_AMD64_ADDR64;
    case OBJ_REL_ADDR32NB: return IMAGE_REL_AMD64_ADDR32NB;
    case OBJ_REL_PC32: return IMAGE_REL_AMD64_REL32;
    default: return 0;
    }
}

static uint32_t align_characteristic(uint32_t align) {
    uint32_t exponent = 0, value = align ? align : 1;
    while (value > 1) { value >>= 1; exponent++; }
    if (exponent > 13) exponent = 13; /* ALIGN_8192BYTES, COFF's own ceiling */
    return (exponent + 1) << IMAGE_SCN_ALIGN_SHIFT;
}

static uint32_t section_characteristics(const ObjSection *section) {
    if (!strcmp(section->name, ".drectve")) return IMAGE_SCN_LNK_INFO | IMAGE_SCN_LNK_REMOVE;
    if (section->flags & OBJ_SECTION_EXEC)
        return IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ |
               align_characteristic(section->align);
    return (section->flags & OBJ_SECTION_NOBITS ? IMAGE_SCN_CNT_UNINITIALIZED_DATA
                                                : IMAGE_SCN_CNT_INITIALIZED_DATA) |
           IMAGE_SCN_MEM_READ | (section->flags & OBJ_SECTION_WRITE ? IMAGE_SCN_MEM_WRITE : 0) |
           align_characteristic(section->align);
}

static bool arm64_instruction_reloc(uint8_t kind) {
    return (kind >= OBJ_REL_ARM64_ADR21 && kind <= OBJ_REL_ARM64_LO12_128) ||
           kind == OBJ_REL_ARM64_TLS_LE_HI12 || kind == OBJ_REL_ARM64_TLS_LE_LO12_NC;
}

static uint16_t coff_machine(IrTarget target) {
    if (ir_target_is_win32(target)) return IMAGE_FILE_MACHINE_I386;
    return target == IR_TARGET_AARCH64_WINDOWS ? IMAGE_FILE_MACHINE_ARM64 : IMAGE_FILE_MACHINE_AMD64;
}

/* Emit local symbols first. Assign the final symbol numbers as we go. */
static void write_symbols(const Object *object, char *table, Buffer *strings, uint32_t *remap, bool pe32) {
    uint32_t next = 0;
    if (pe32) {
        /* Generated code has no x86 exception handlers of its own. */
        memcpy(table, "@feat.00", 8);
        put_u32(table + 8, 1);
        put_u16(table + 12, UINT16_MAX); /* Absolute symbol. */
        table[16] = IMAGE_SYM_CLASS_STATIC;
        next++;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t index = 0; index < object->symbols.length; index++) {
            const ObjSymbol *symbol = &object->symbols.data[index];
            bool external = (symbol->flags & OBJ_SYMBOL_GLOBAL) || symbol->section == OBJ_UNDEF;
            if (external != pass) continue;
            char *entry = table + 18 * next;
            remap[index] = next++;
            size_t length = strlen(symbol->name);
            if (length <= 8) memcpy(entry, symbol->name, length);
            else put_u32(entry + 4, strings_add(strings, symbol->name));
            if (symbol->section != OBJ_UNDEF) {
                put_u32(entry + 8, (uint32_t)symbol->offset);
                put_u16(entry + 12, (uint16_t)(symbol->section + 1));
            }
            if (symbol->flags & OBJ_SYMBOL_FUNCTION) put_u16(entry + 14, IMAGE_SYM_DTYPE_FUNCTION << 4);
            entry[16] = external ? IMAGE_SYM_CLASS_EXTERNAL : IMAGE_SYM_CLASS_STATIC;
        }
    }
}

static bool write_section(const ObjSection *section, uint16_t machine, const uint32_t *remap,
                          Buffer *strings, char *header, char *image, uint32_t *cursor) {
    size_t length = strlen(section->name);
    if (length <= 8) memcpy(header, section->name, length);
    else {
        char reference[16];
        int written = snprintf(reference, sizeof reference, "/%u", (unsigned)strings_add(strings, section->name));
        if (written < 0 || written > 8) return false;
        memcpy(header, reference, (size_t)written);
    }

    char *bytes = image + *cursor;
    bool nobits = (section->flags & OBJ_SECTION_NOBITS) != 0;
    put_u32(header + 16, (uint32_t)(nobits ? section->nobits_size : section->data.length));
    if (!nobits) {
        put_u32(header + 20, *cursor);
        if (section->data.length) memcpy(bytes, section->data.data, section->data.length);
        *cursor += (uint32_t)section->data.length;
    }
    uint32_t count = section->relocs.length;
    bool extended = count >= UINT16_MAX;
    put_u32(header + 24, *cursor);
    put_u16(header + 32, extended ? UINT16_MAX : (uint16_t)count);
    put_u32(header + 36, section_characteristics(section) | (extended ? IMAGE_SCN_LNK_NRELOC_OVFL : 0));
    if (extended) {
        /* The first record counts itself and all following relocations. */
        put_u32(image + *cursor, count + 1);
        *cursor += 10;
    }
    for (uint32_t index = 0; index < count; index++) {
        const ObjReloc *reloc = &section->relocs.data[index];
        uint16_t type = reloc_type(reloc->kind, machine);
        bool instruction = machine == IMAGE_FILE_MACHINE_ARM64 && arm64_instruction_reloc(reloc->kind);
        unsigned width = reloc->kind == OBJ_REL_ABS64 ? 8 : 4;
        if (!type || (instruction && reloc->addend) || !bytes_fit(section->data.length, reloc->offset, width))
            return false;
        char *record = image + *cursor;
        put_u32(record, reloc->offset);
        put_u32(record + 4, remap[reloc->symbol]);
        put_u16(record + 8, type);
        *cursor += 10;
        if (instruction) continue;
        /* REL32 measures from the end of the field. Patch only the emitted bytes. */
        uint64_t value = (uint64_t)reloc->addend + (reloc->kind == OBJ_REL_PC32 ? 4 : 0);
        put_word(bytes + reloc->offset, value, width);
    }
    return true;
}

char *coff_write(const Object *object, IrTarget target, size_t *length) {
    uint16_t machine = coff_machine(target);
    bool pe32 = machine == IMAGE_FILE_MACHINE_I386;
    uint32_t sections = object->sections.length;
    if (sections > INT16_MAX) return NULL;
    uint32_t cursor = 20 + 40 * sections;
    uint64_t symbol_offset = cursor;
    for (uint32_t index = 0; index < sections; index++) {
        const ObjSection *section = &object->sections.data[index];
        uint32_t count = section->relocs.length;
        if (section->flags & OBJ_SECTION_NOBITS) {
            if (count || section->nobits_size > UINT32_MAX) return NULL;
        } else {
            if (section->data.length > UINT32_MAX) return NULL;
            symbol_offset += section->data.length;
        }
        symbol_offset += 10ull * count + (count >= UINT16_MAX ? 10 : 0);
    }

    /* Reserve the section area once. Populate strings in symbol order before
     * adding long section names so the object stays reproducible. */
    uint64_t symbols = (uint64_t)object->symbols.length + pe32;
    if (symbol_offset + 18 * symbols > UINT32_MAX) return NULL;
    Buffer out = {0}, strings = {0};
    uint32_t *remap = malloc((size_t)object->symbols.length * sizeof *remap);
    buffer_zero(&out, (size_t)(symbol_offset + 18 * symbols));
    buffer_u32(&strings, 0);
    write_symbols(object, out.data + symbol_offset, &strings, remap, pe32);
    put_u16(out.data, machine);
    put_u16(out.data + 2, (uint16_t)sections);
    put_u32(out.data + 8, (uint32_t)symbol_offset);
    put_u32(out.data + 12, (uint32_t)symbols);
    for (uint32_t index = 0; index < sections; index++) {
        char *header = out.data + 20 + 40 * index;
        if (!write_section(&object->sections.data[index], machine, remap, &strings, header, out.data, &cursor)) {
            free(out.data);
            out.data = NULL;
            break;
        }
    }
    if (out.data) {
        put_u32(strings.data, (uint32_t)strings.length);
        buffer_put(&out, strings.data, strings.length);
        if (length) *length = out.length;
    }
    free(remap);
    free(strings.data);
    return out.data;
}

enum {
    IMAGE_SYM_UNDEFINED = 0,
    IMAGE_SYM_ABSOLUTE = -1, /* stored as the 16-bit pattern 0xffff, read back through int16_t */
    IMAGE_SYM_DEBUG = -2,    /* stored as 0xfffe, likewise */
    IMAGE_SYM_CLASS_WEAK_EXTERNAL = 105,
    IMAGE_REL_AMD64_REL32_1 = 0x0005, /* .._2 .._3 .._4 .._5 follow immediately after */
    IMAGE_REL_AMD64_REL32_5 = 0x0009
};

static size_t coff_name_length(const char *raw, size_t limit) {
    size_t length = 0;
    while (length < limit && raw[length]) length++;
    return length;
}

static const char *coff_string(Arena *arena, const char *table, uint64_t size, uint64_t offset,
                               const char **error) {
    const char *end;
    if (offset < 4 || offset >= size || !(end = memchr(table + offset, 0, (size_t)(size - offset)))) {
        *error = "malformed COFF string table name";
        return NULL;
    }
    return arena_strndup(arena, table + offset, (size_t)(end - (table + offset)));
}

/* A short (<=8-byte) section/symbol name is stored inline, padded with
 * zeroes; a longer one is "/offset" (ASCII decimal, NUL or space padded)
 * into the COFF string table that follows the symbol table. `raw` is the
 * 8-byte field itself. NULL (with *error set) if the string-table reference
 * is malformed or out of bounds. */
static const char *coff_name(Arena *arena, const char raw[8], const char *strtab, uint64_t strtab_size,
                             const char **error) {
    if (raw[0] == '/') {
        uint64_t offset = 0;
        int index;
        for (index = 1; index < 8 && raw[index] >= '0' && raw[index] <= '9'; index++)
            offset = offset * 10 + (uint64_t)(raw[index] - '0');
        return coff_string(arena, strtab, strtab_size, offset, error);
    }
    return arena_strndup(arena, raw, coff_name_length(raw, 8));
}

/* A symbol's own 8-byte Name field doubles as a string-table reference: zero
 * in the first four bytes means the last four are a little-endian offset,
 * exactly like a section's "/offset" form above but without the slash. */
static const char *coff_symbol_name(Arena *arena, const char raw[8], const char *strtab,
                                    uint64_t strtab_size, const char **error) {
    if (!read_u32(raw)) return coff_string(arena, strtab, strtab_size, read_u32(raw + 4), error);
    return arena_strndup(arena, raw, coff_name_length(raw, 8));
}

/* A section this backend has no use for reading back, the same way elf_read
 * drops ELF's own debug/unwind/note sections: linker directives (`.drectve`,
 * always IMAGE_SCN_LNK_REMOVE) and CodeView debug info (`.debug$S` and
 * kin) -- `.pdata`/`.xdata` are deliberately NOT here, since this backend
 * does emit and rely on Windows' own SEH unwind tables, unlike ELF's
 * `.eh_frame`. */
static bool coff_is_dropped_section(const char *name, uint32_t characteristics) {
    return (characteristics & IMAGE_SCN_LNK_REMOVE) != 0 || !strncmp(name, ".debug$", 7);
}

static bool directive_is(const char *text, const char *keyword, size_t length) {
    size_t index;
    for (index = 0; index < length; index++)
        if (tolower((unsigned char)text[index]) != keyword[index]) return false;
    return true;
}

static char *copy_directive_value(Object *object, const char *text, const char *end) {
    char *payload = arena_alloc(object->arena, (size_t)(end - text) + 1), *cursor = payload;
    while (text < end) {
        if (*text != '"') *cursor++ = *text;
        text++;
    }
    *cursor = 0;
    return payload;
}

static void read_export_directive(Object *object, const char *text, const char *end) {
    char *payload = copy_directive_value(object, text, end), *option, *alias;
    option = strchr(payload, ',');
    while (option) {
        char *next = strchr(option + 1, ',');
        size_t length = next ? (size_t)(next - option - 1) : strlen(option + 1);
        *option = 0;
        if (!((length == 4 && directive_is(option + 1, "data", 4)) ||
              (length == 7 && directive_is(option + 1, "private", 7)))) {
            object->unsupported_exports = true;
            return;
        }
        option = next;
    }
    alias = strchr(payload, '=');
    if (alias) *alias++ = 0;
    if (!*payload || (alias && !*alias)) {
        object->unsupported_exports = true;
        return;
    }
    ObjAlias symbol = {payload, alias};
    VECTOR_PUSH(object->arena, object->exports, symbol);
}

static void read_directives(Object *object, const char *data, size_t length) {
    const char *cursor = data, *end = data + length;
    while (cursor < end) {
        const char *token;
        bool quoted = false;
        while (cursor < end && (!*cursor || isspace((unsigned char)*cursor))) cursor++;
        token = cursor;
        while (cursor < end && *cursor && (quoted || !isspace((unsigned char)*cursor))) {
            if (*cursor == '"') quoted = !quoted;
            cursor++;
        }
        if (token < cursor && *token == '"') token++;
        if (token == cursor || (*token != '/' && *token != '-')) continue;
        if (cursor - token >= 8 && directive_is(token + 1, "export:", 7)) {
            if (quoted) object->unsupported_exports = true;
            else read_export_directive(object, token + 8, cursor);
        } else if (cursor - token > 9 && directive_is(token + 1, "include:", 8) && !quoted) {
            const char *name = copy_directive_value(object, token + 9, cursor);
            if (*name) VECTOR_PUSH(object->arena, object->forced_symbols, name);
        } else if (cursor - token >= 15 && directive_is(token + 1, "alternatename:", 14) && !quoted) {
            char *name = copy_directive_value(object, token + 15, cursor), *equals = strchr(name, '=');
            if (equals && equals != name && equals[1]) {
                ObjAlias alias = {name, equals + 1};
                *equals = 0;
                VECTOR_PUSH(object->arena, object->aliases, alias);
            }
        }
    }
}

static unsigned arm64_load_scale(uint32_t instruction) {
    return (instruction & 0x04800000u) == 0x04800000u ? 4 : instruction >> 30;
}

static uint8_t coff_arm64_reloc_kind(uint16_t type, uint32_t instruction, const char **error) {
    switch (type) {
    case IMAGE_REL_ARM64_ADDR32: return OBJ_REL_ABS32;
    case IMAGE_REL_ARM64_ADDR32NB: return OBJ_REL_ADDR32NB;
    case IMAGE_REL_ARM64_BRANCH26: return OBJ_REL_ARM64_CALL26;
    case IMAGE_REL_ARM64_PAGEBASE_REL21: return OBJ_REL_ARM64_ADRP;
    case IMAGE_REL_ARM64_REL21: return OBJ_REL_ARM64_ADR21;
    case IMAGE_REL_ARM64_PAGEOFFSET_12A: return OBJ_REL_ARM64_LO12;
    case IMAGE_REL_ARM64_PAGEOFFSET_12L: return (uint8_t)(OBJ_REL_ARM64_LO12 + arm64_load_scale(instruction));
    case IMAGE_REL_ARM64_SECREL: return OBJ_REL_SECREL32;
    case IMAGE_REL_ARM64_SECREL_HIGH12A: return OBJ_REL_ARM64_TLS_LE_HI12;
    case IMAGE_REL_ARM64_SECREL_LOW12A: return OBJ_REL_ARM64_TLS_LE_LO12_NC;
    case IMAGE_REL_ARM64_ADDR64: return OBJ_REL_ABS64;
    case IMAGE_REL_ARM64_BRANCH19: return OBJ_REL_ARM64_BRANCH19;
    case IMAGE_REL_ARM64_BRANCH14: return OBJ_REL_ARM64_BRANCH14;
    case IMAGE_REL_ARM64_REL32: return OBJ_REL_PC32;
    default: *error = "unsupported ARM64 COFF relocation type"; return 0;
    }
}

static int64_t signed_field(uint32_t bits, uint32_t sign) {
    return (int64_t)bits - ((bits & sign) ? 2 * (int64_t)sign : 0);
}

static int64_t arm64_implicit_addend(uint16_t type, uint32_t instruction) {
    uint32_t low12 = (instruction >> 10) & 0xfff;
    switch (type) {
    case IMAGE_REL_ARM64_BRANCH26: return signed_field(instruction & 0x3ffffff, 0x2000000) * 4;
    case IMAGE_REL_ARM64_BRANCH19: return signed_field((instruction >> 5) & 0x7ffff, 0x40000) * 4;
    case IMAGE_REL_ARM64_BRANCH14: return signed_field((instruction >> 5) & 0x3fff, 0x2000) * 4;
    case IMAGE_REL_ARM64_PAGEBASE_REL21: case IMAGE_REL_ARM64_REL21:
        return signed_field(((instruction >> 3) & 0x1ffffc) | ((instruction >> 29) & 3), 0x100000);
    case IMAGE_REL_ARM64_PAGEOFFSET_12A: return low12;
    case IMAGE_REL_ARM64_PAGEOFFSET_12L: return (int64_t)low12 << arm64_load_scale(instruction);
    case IMAGE_REL_ARM64_SECREL_HIGH12A: return (int64_t)low12 << 12;
    case IMAGE_REL_ARM64_SECREL_LOW12A: return low12;
    default: return 0;
    }
}

static uint8_t coff_reloc_kind(uint16_t type, bool pe32, uint32_t *trailing, const char **error) {
    *trailing = 0;
    if (pe32) {
        switch (type) {
        case IMAGE_REL_I386_DIR32: return OBJ_REL_ABS32;
        case IMAGE_REL_I386_DIR32NB: return OBJ_REL_ADDR32NB;
        case IMAGE_REL_I386_SECREL: return OBJ_REL_SECREL32;
        case IMAGE_REL_I386_REL32: return OBJ_REL_PC32;
        default:
            *error = "unsupported i386 COFF relocation type";
            return 0;
        }
    }
    switch (type) {
    case IMAGE_REL_AMD64_ADDR64: return OBJ_REL_ABS64;
    case IMAGE_REL_AMD64_ADDR32NB: return OBJ_REL_ADDR32NB;
    case IMAGE_REL_AMD64_SECREL: return OBJ_REL_SECREL32;
    default:
        if (type >= IMAGE_REL_AMD64_REL32_1 && type <= IMAGE_REL_AMD64_REL32_5) {
            *trailing = type - IMAGE_REL_AMD64_REL32_1 + 1; /* _1..​_5: that many extra trailing bytes */
            return OBJ_REL_PC32;
        }
        if (type == 0x0004 /* IMAGE_REL_AMD64_REL32 */) return OBJ_REL_PC32;
        *error = "unsupported x86-64 COFF relocation type";
        return 0;
    }
}

/* GNU as marks unwind fragments LINK_ONCE_DISCARD without giving them a
 * key. Their suffix identifies the owning .text$ section in this object. */
static void associate_unwind(Object *object) {
    Arena scratch = {0};
    Map code = {0};
    for (uint32_t i = 0; i < object->sections.length; i++) {
        ObjSection *s = &object->sections.data[i];
        if (s->comdat && (!strncmp(s->name, ".text$", 6) || !strncmp(s->name, ".text.", 6)))
            map_put(&scratch, &code, s->name + 6, strlen(s->name + 6), i + 1);
    }
    for (uint32_t i = 0; i < object->sections.length; i++) {
        ObjSection *s = &object->sections.data[i];
        ObjComdat *c = s->comdat;
        if (!c || c->key || c->selection != OBJ_COMDAT_ANY ||
            (strncmp(s->name, ".pdata", 6) && strncmp(s->name, ".xdata", 6)) ||
            (s->name[6] != '$' && s->name[6] != '.')) continue;
        uint32_t owner = map_get(&code, s->name + 7, strlen(s->name + 7));
        if (owner) {
            c->selection = OBJ_COMDAT_ASSOCIATIVE;
            c->parent = owner - 1;
        }
    }
    arena_free(&scratch);
}

const char *coff_read(Object *object, IrTarget platform, const char *data, size_t length, bool symbols_only) {
    uint16_t machine = coff_machine(platform);
    static const unsigned char bigobj_id[16] = {
        0xc7,0xa1,0xba,0xd1,0xee,0xba,0xa9,0x4b,0xaf,0x20,0xfa,0xf6,0x6a,0xa4,0xdc,0xb8
    };
    uint32_t section_count, symtab_offset, symbol_count, header_size, symbol_size;
    uint32_t *section_map;       /* COFF section index (1-based) -> 1 + Object section index, or 0 */
    uint32_t *symbol_map = NULL; /* COFF symbol table index -> 1 + Object symbol index, or 0 if unusable */
    const char *strtab = NULL;
    const char *sxdata = NULL;
    uint32_t sxdata_count = 0;
    uint64_t strtab_size = 0;
    uint32_t index;
    const char *error = NULL;
    bool pe32 = machine == IMAGE_FILE_MACHINE_I386, arm64 = machine == IMAGE_FILE_MACHINE_ARM64;

    if (!bytes_fit(length, 0, 20)) return "truncated COFF header";
    bool big = !read_u16(data) && read_u16(data + 2) == 0xffff && read_u16(data + 4) >= 2;
    if (big && (!bytes_fit(length, 0, 56) || memcmp(data + 12, bigobj_id, sizeof bigobj_id)))
        return "invalid COFF BigObj header";
    if (read_u16(data + (big ? 6 : 0)) != machine)
        return pe32 ? "not an i386 COFF object" : arm64 ? "not an ARM64 COFF object" : "not an x86-64 COFF object";
    section_count = big ? read_u32(data + 44) : read_u16(data + 2);
    symtab_offset = read_u32(data + (big ? 48 : 8));
    symbol_count = read_u32(data + (big ? 52 : 12));
    header_size = big ? 56 : 20u + read_u16(data + 16);
    symbol_size = big ? 20 : 18;

    /* The string table follows all symbols, including auxiliary records.
     * Its first four bytes store its total size, including the size field. */
    if (symbol_count) {
        uint64_t size = (uint64_t)symbol_count * symbol_size;
        uint64_t strtab_offset = (uint64_t)symtab_offset + size;
        if (!bytes_fit(length, symtab_offset, size)) return "truncated symbol table";
        if (!bytes_fit(length, strtab_offset, 4)) return "truncated string table";
        strtab_size = read_u32(data + strtab_offset);
        if (!bytes_fit(length, strtab_offset, strtab_size)) return "truncated string table";
        strtab = data + strtab_offset;
    }

    if (!bytes_fit(length, header_size, (uint64_t)section_count * 40))
        return "truncated section header table";

    VECTOR_INIT(object->arena, object->sections, section_count);
    section_map = calloc(section_count ? section_count : 1, sizeof *section_map);
    for (index = 0; index < section_count; index++) {
        const char *shdr = data + header_size + (uint64_t)index * 40;
        uint32_t raw_size = read_u32(shdr + 16), raw_offset = read_u32(shdr + 20);
        uint32_t characteristics = read_u32(shdr + 36);
        const char *name = coff_name(object->arena, shdr, strtab, strtab_size, &error);
        if (error) goto done;
        if (pe32 && raw_size && !strcmp(name, ".sxdata")) {
            if (symbols_only) continue;
            if (sxdata || raw_size % 4 || !bytes_fit(length, raw_offset, raw_size)) {
                error = "invalid COFF SafeSEH table";
                goto done;
            }
            sxdata = data + raw_offset;
            sxdata_count = raw_size / 4;
            continue;
        }
        if (!strcmp(name, ".drectve")) {
            if (!bytes_fit(length, raw_offset, raw_size)) { error = "truncated COFF linker directives"; goto done; }
            if (!symbols_only) read_directives(object, data + raw_offset, raw_size);
            continue;
        }
        if (coff_is_dropped_section(name, characteristics)) continue;
        {
            ObjSection section = {0};
            uint32_t align_field = (characteristics >> IMAGE_SCN_ALIGN_SHIFT) & 0xf;
            section.name = name;
            section.align = align_field ? 1u << (align_field - 1) : 1;
            section.flags = (characteristics & IMAGE_SCN_MEM_WRITE ? OBJ_SECTION_WRITE : 0) |
                            (characteristics & IMAGE_SCN_MEM_EXECUTE ? OBJ_SECTION_EXEC : 0) |
                            (coff_section_named(name, ".tls") ? OBJ_SECTION_TLS : 0) |
                            (characteristics & IMAGE_SCN_CNT_UNINITIALIZED_DATA ? OBJ_SECTION_NOBITS : 0);
            if (!symbols_only && (characteristics & IMAGE_SCN_LNK_COMDAT))
                section.comdat = arena_alloc(object->arena, sizeof *section.comdat);
            if (section.flags & OBJ_SECTION_NOBITS) {
                section.nobits_size = raw_size;
            } else if (!symbols_only) {
                if (!bytes_fit(length, raw_offset, raw_size)) { error = "truncated section"; goto done; }
                if (raw_size) buffer_put(&section.data, data + raw_offset, raw_size);
            }
            /* The file may contain several input sections with the same name. */
            VECTOR_PUSH(object->arena, object->sections, section);
            section_map[index] = object->sections.length;
        }
    }

    if (!symbols_only && symbol_count) {
        VECTOR_INIT(object->arena, object->symbols, symbol_count);
        symbol_map = calloc(symbol_count, sizeof *symbol_map);
    }
    for (index = 0; index < symbol_count;) {
        const char *sym = data + symtab_offset + (uint64_t)index * symbol_size;
        int32_t section_number = big ? (int32_t)read_u32(sym + 12) : (int16_t)read_u16(sym + 12);
        uint16_t sym_type = read_u16(sym + symbol_size - 4);
        uint8_t storage_class = (uint8_t)sym[symbol_size - 2], aux_count = (uint8_t)sym[symbol_size - 1];
        bool is_global = storage_class == IMAGE_SYM_CLASS_EXTERNAL || storage_class == IMAGE_SYM_CLASS_WEAK_EXTERNAL;
        const char *name;
        uint32_t obj_section, obj_flags = 0;
        uint64_t obj_offset, obj_size = 0;

        if (aux_count >= symbol_count - index) { error = "truncated COFF auxiliary symbols"; goto done; }
        if (symbols_only && (!is_global ||
                            (storage_class == IMAGE_SYM_CLASS_WEAK_EXTERNAL && section_number == IMAGE_SYM_UNDEFINED))) {
            index += 1 + aux_count;
            continue;
        }
        name = coff_symbol_name(object->arena, sym, strtab, strtab_size, &error);
        if (error) goto done;

        if (section_number == IMAGE_SYM_UNDEFINED) {
            if (storage_class == IMAGE_SYM_CLASS_EXTERNAL) obj_size = read_u32(sym + 8);
            obj_section = obj_size ? OBJ_COMMON : OBJ_UNDEF;
            obj_offset = obj_size ? 1 : 0;
            while (obj_offset < obj_size && obj_offset < 32) obj_offset *= 2;
        } else if (section_number == IMAGE_SYM_ABSOLUTE) {
            obj_section = OBJ_ABS;
            obj_offset = read_u32(sym + 8);
            if (pe32 && !strcmp(name, "@feat.00")) object->safe_seh = (obj_offset & 1) != 0;
        } else if (section_number == IMAGE_SYM_DEBUG) {
            index += 1 + aux_count;
            continue; /* a .file/.text-like debug-only symbol: never referenced by a relocation */
        } else if (section_number >= 1 && (uint32_t)section_number <= section_count &&
                  section_map[section_number - 1]) {
            obj_section = section_map[section_number - 1] - 1;
            obj_offset = read_u32(sym + 8);
        } else if (section_number >= 1 && (uint32_t)section_number <= section_count) {
            index += 1 + aux_count;
            continue; /* defined only inside a section we dropped: unused, skip it */
        } else {
            error = "malformed symbol section number";
            goto done;
        }
        if (is_global) obj_flags |= OBJ_SYMBOL_GLOBAL;
        if (storage_class == IMAGE_SYM_CLASS_WEAK_EXTERNAL) {
            obj_flags |= OBJ_SYMBOL_WEAK;
            if (obj_section == OBJ_UNDEF && aux_count == 1) {
                const char *aux = sym + symbol_size;
                uint32_t target = read_u32(aux), mode = read_u32(aux + 4);
                if (target >= symbol_count) { error = "invalid weak COFF symbol fallback"; goto done; }
                if (mode == IMAGE_WEAK_EXTERN_SEARCH_NOLIBRARY || mode == IMAGE_WEAK_EXTERN_SEARCH_LIBRARY ||
                    mode == IMAGE_WEAK_EXTERN_SEARCH_ALIAS) {
                    ObjAlias alias = {name, coff_symbol_name(object->arena, data + symtab_offset + (uint64_t)target * symbol_size,
                                                              strtab, strtab_size, &error)};
                    if (error) goto done;
                    VECTOR_PUSH(object->arena, object->aliases, alias);
                    if (mode != IMAGE_WEAK_EXTERN_SEARCH_LIBRARY) obj_flags |= OBJ_SYMBOL_NO_ARCHIVE_SEARCH;
                }
            }
        }
        if ((sym_type >> 4) == IMAGE_SYM_DTYPE_FUNCTION) obj_flags |= OBJ_SYMBOL_FUNCTION;
        if (obj_section < object->sections.length) {
            ObjSection *section = &object->sections.data[obj_section];
            ObjComdat *comdat = section->comdat;
            if (comdat && storage_class == IMAGE_SYM_CLASS_STATIC && aux_count == 1 &&
                !obj_offset && !sym_type && !strcmp(name, section->name)) {
                const char *aux = sym + symbol_size;
                comdat->selection = (uint8_t)aux[14];
                if (comdat->selection == OBJ_COMDAT_ASSOCIATIVE) {
                    uint32_t parent = read_u16(aux + 12);
                    if (big) parent |= (uint32_t)read_u16(aux + 16) << 16;
                    if (!parent || parent > section_count || !section_map[parent - 1]) {
                        error = "invalid associative COMDAT parent section";
                        goto done;
                    }
                    comdat->parent = section_map[parent - 1] - 1;
                }
            } else if (comdat && is_global && !comdat->key) {
                comdat->key = name;
            }
        }
        /* COFF relocations and SafeSEH entries use symbol indices. Several
         * symbols may legitimately have the same section name. */
        ObjSymbol symbol = {name, obj_flags, obj_section, obj_offset, obj_size};
        VECTOR_PUSH(object->arena, object->symbols, symbol);
        if (symbol_map) symbol_map[index] = object->symbols.length;
        index += 1 + aux_count;
    }

    if (!symbols_only && !pe32) associate_unwind(object);
    for (index = 0; index < sxdata_count; index++) {
        uint32_t symbol = read_u32(sxdata + (size_t)index * 4);
        if (symbol >= symbol_count || !symbol_map[symbol]) {
            error = "invalid COFF SafeSEH handler symbol";
            goto done;
        }
        VECTOR_PUSH(object->arena, object->safe_handlers, symbol_map[symbol] - 1);
    }

    for (index = 0; !symbols_only && index < section_count; index++) {
        const char *shdr = data + header_size + (uint64_t)index * 40;
        uint32_t reloc_offset = read_u32(shdr + 24);
        uint32_t reloc_count = read_u16(shdr + 32);
        bool extended = (read_u32(shdr + 36) & IMAGE_SCN_LNK_NRELOC_OVFL) != 0;
        if (!section_map[index]) continue;
        if (extended) {
            uint32_t records = bytes_fit(length, reloc_offset, 10) ? read_u32(data + reloc_offset) : 0;
            if (reloc_count != UINT16_MAX || records <= UINT16_MAX) {
                error = "invalid extended COFF relocation count";
                goto done;
            }
            reloc_count = records;
        }
        if (!bytes_fit(length, reloc_offset, (uint64_t)reloc_count * 10)) {
            error = "truncated relocation table";
            goto done;
        }
        ObjSection *target = &object->sections.data[section_map[index] - 1];
        VECTOR_INIT(object->arena, target->relocs, reloc_count);
        for (uint32_t item = extended ? 1 : 0; item < reloc_count; item++) {
            const char *rel = data + reloc_offset + (uint64_t)item * 10;
            uint32_t virtual_address = read_u32(rel), symbol_index = read_u32(rel + 4);
            uint16_t type = read_u16(rel + 8);
            uint32_t trailing = 0;
            uint8_t kind;
            if (!type) continue; /* IMAGE_REL_*_ABSOLUTE */
            if (!bytes_fit(target->data.length, virtual_address, 4)) {
                error = "relocation out of bounds";
                goto done;
            }
            const char *field = target->data.data + virtual_address;
            uint32_t word = read_u32(field);
            kind = arm64 ? coff_arm64_reloc_kind(type, word, &error) : coff_reloc_kind(type, pe32, &trailing, &error);
            if (error) goto done;
            if (symbol_index >= symbol_count || !symbol_map[symbol_index]) {
                error = "relocation refers to an unusable symbol";
                goto done;
            }
            ObjReloc reloc = {.offset = virtual_address, .symbol = symbol_map[symbol_index] - 1, .kind = kind};
            if (kind == OBJ_REL_ABS64) {
                if (!bytes_fit(target->data.length, virtual_address, 8)) {
                    error = "relocation out of bounds";
                    goto done;
                }
                reloc.addend = (int64_t)read_u64(field);
            } else if (arm64 && arm64_instruction_reloc(kind)) {
                reloc.addend = arm64_implicit_addend(type, word);
            } else {
                reloc.addend = (int32_t)word;
                if (kind == OBJ_REL_PC32) reloc.addend -= 4 + trailing;
            }
            target->relocs.data[target->relocs.length++] = reloc;
        }
    }

done:
    free(section_map);
    free(symbol_map);
    return error;
}
