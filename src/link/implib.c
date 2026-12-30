/* See implib.h. Field layouts are written by hand, the same choice coff.c
 * already made for real COFF objects, and for the same reason: no system
 * header dependency. */
#include <string.h>

#include "object/bytes.h"
#include "implib.h"

enum {
    IMPORT_OBJECT_HDR_SIG2 = 0xffff,
    IMAGE_FILE_MACHINE_I386 = 0x014c,
    IMAGE_FILE_MACHINE_AMD64 = 0x8664,
    IMAGE_FILE_MACHINE_ARM64 = 0xaa64,
    NAME_TYPE_ORDINAL = 0,
    NAME_TYPE_NO_PREFIX = 2,
    NAME_TYPE_UNDECORATE = 3,
    NAME_TYPE_EXPORT_AS = 4
};

/* The record's two trailing strings are NUL-terminated but not otherwise
 * bounded, so a hostile or truncated SizeOfData could run a naive strlen
 * past the member's own end; this scans no further than `limit` bytes,
 * returning false if no NUL turns up in time. Mirrors coff_name_length's
 * own reason for not using libc's (POSIX-only) strnlen. */
static bool bounded_string(const char *data, size_t limit, size_t *out_length) {
    size_t index;
    for (index = 0; index < limit; index++) {
        if (!data[index]) { *out_length = index; return true; }
    }
    return false;
}

bool implib_is_record(const char *data, size_t length) {
    /* A BigObj header shares the two signature words, but has version >= 2. */
    return bytes_fit(length, 0, 6) && read_u16(data) == 0 && read_u16(data + 2) == IMPORT_OBJECT_HDR_SIG2 &&
           read_u16(data + 4) == 0;
}

const char *implib_read(ImportRecord *record, const char *data, size_t length) {
    uint16_t machine, ordinal_or_hint, type_info, name_type;
    uint32_t size_of_data;
    uint64_t strings_offset = 20;
    size_t name_length, dll_length;
    const char *name, *dll_name;

    memset(record, 0, sizeof *record);
    if (!implib_is_record(data, length)) return "not a short-import record";
    if (!bytes_fit(length, 0, 20)) return "truncated short-import record header";

    machine = read_u16(data + 6);
    if (machine != IMAGE_FILE_MACHINE_I386 && machine != IMAGE_FILE_MACHINE_AMD64 && machine != IMAGE_FILE_MACHINE_ARM64)
        return "unsupported short-import record machine";
    size_of_data = read_u32(data + 12);
    ordinal_or_hint = read_u16(data + 16);
    type_info = read_u16(data + 18);
    name_type = (type_info >> 2) & 7;

    if (!bytes_fit(length, strings_offset, size_of_data))
        return "short-import record's data runs past the end of its member";

    /* Two NUL-terminated strings follow, regardless of NameType: the import
     * name first (a plain decimal "#<ordinal>" label when NameType is
     * IMPORT_OBJECT_ORDINAL, per the PE/COFF spec, since this project never
     * reads that label either way), then the DLL name. */
    name = data + strings_offset;
    if (!bounded_string(name, (size_t)size_of_data, &name_length))
        return "short-import record's import name is not NUL-terminated";
    dll_name = name + name_length + 1;
    if (!bounded_string(dll_name, (size_t)size_of_data - name_length - 1, &dll_length))
        return "short-import record's DLL name is not NUL-terminated";

    record->name = name;
    record->dll_name = dll_name;
    record->export_name = name;
    record->export_name_length = name_length;
    if (name_type == NAME_TYPE_NO_PREFIX || name_type == NAME_TYPE_UNDECORATE) {
        if (*name == '?' || *name == '@' || *name == '_') {
            record->export_name++;
            record->export_name_length--;
        }
        if (name_type == NAME_TYPE_UNDECORATE)
            record->export_name_length = strcspn(record->export_name, "@");
    } else if (name_type == NAME_TYPE_EXPORT_AS) {
        record->export_name = dll_name + dll_length + 1;
        if (!bounded_string(record->export_name, size_of_data - name_length - dll_length - 2,
                            &record->export_name_length))
            return "short-import record's export name is not NUL-terminated";
    } else if (name_type > NAME_TYPE_EXPORT_AS) {
        return "unsupported short-import name type";
    }
    if (!name_length || !dll_length || (name_type != NAME_TYPE_ORDINAL && !record->export_name_length))
        return "empty name in short-import record";
    record->ordinal_or_hint = ordinal_or_hint;
    record->by_ordinal = name_type == NAME_TYPE_ORDINAL;
    record->pe32 = machine == IMAGE_FILE_MACHINE_I386;
    record->arm64 = machine == IMAGE_FILE_MACHINE_ARM64;
    record->type = (uint8_t)(type_info & 0x3);
    return NULL;
}

/* GNU dlltool spreads one DLL's imports across several COFF members.
 * A stub references the descriptor's head, which references the name
 * object. Resolve both edges by symbol, independent of archive order. */
typedef struct {
    const char *from, *to;
    ImportRecord record;
} ImportPart;

static bool gnu_candidate(const ArchiveMember *m) {
    if (m->length < 20 || read_u16(m->data + 16)) return false;
    unsigned count = read_u16(m->data + 2);
    if (!bytes_fit(m->length, 20, count * 40)) return false;
    for (unsigned i = 0; i < count; i++) {
        const char *s = m->data + 20 + i * 40;
        if (!memcmp(s, ".idata$7", 8) || !memcmp(s, ".idata$2", 8)) return true;
    }
    return false;
}

static const char *import_string(Arena *arena, const Buffer *b, size_t offset) {
    if (b->length <= offset) return NULL;
    const char *s = b->data + offset, *end = memchr(s, 0, b->length - offset);
    return end && end != s ? arena_strndup(arena, s, (size_t)(end - s)) : NULL;
}

static bool gnu_part(ImportPart *part, Arena *arena, const Object *o) {
    const ObjSection *hint = NULL, *iat = NULL;
    for (uint32_t i = 0; i < o->sections.length; i++) {
        const ObjSection *s = &o->sections.data[i];
        if (!strcmp(s->name, ".idata$6")) hint = s;
        if (!strcmp(s->name, ".idata$5")) iat = s;
    }
    for (uint32_t i = 0; i < o->symbols.length; i++) {
        const ObjSymbol *sym = &o->symbols.data[i];
        if (!(sym->flags & OBJ_SYMBOL_GLOBAL)) continue;
        if (sym->section == OBJ_UNDEF) {
            if (part->to) return false;
            part->to = sym->name;
            continue;
        }
        if (sym->section >= o->sections.length) continue;
        const ObjSection *s = &o->sections.data[sym->section];
        if (!strcmp(s->name, ".idata$7") && strstr(sym->name, "_iname")) {
            part->from = sym->name;
            part->record.dll_name = import_string(arena, &s->data, (size_t)sym->offset);
            return part->record.dll_name != NULL;
        }
        if (!strcmp(s->name, ".idata$2") && strstr(sym->name, "_head_")) part->from = sym->name;
        if (s == iat && !strncmp(sym->name, "__imp_", 6)) part->record.name = sym->name + 6;
        if (s->flags & OBJ_SECTION_EXEC) part->record.type = IMPLIB_CODE;
    }
    if (!part->to) return false;
    if (part->from) return strstr(part->to, "_iname") != NULL;
    if (!iat || !part->record.name || !*part->record.name || !strstr(part->to, "_head_")) return false;
    if (hint && hint->data.length > 2) {
        part->record.export_name = import_string(arena, &hint->data, 2);
        if (!part->record.export_name) return false;
        part->record.export_name_length = strlen(part->record.export_name);
        part->record.ordinal_or_hint = read_u16(hint->data.data);
    } else {
        const Buffer *buf = &iat->data;
        if (buf->length != 8 || !(read_u64(buf->data) >> 63)) return false;
        part->record.ordinal_or_hint = read_u16(buf->data);
        part->record.by_ordinal = true;
    }
    return true;
}

void implib_index(ImportIndex *index, Archive *archive, IrTarget target) {
    Arena scratch = {0};
    Arena *arena = archive->arena;
    Map links = {0};
    bool pe32 = ir_target_is_win32(target), arm64 = target == IR_TARGET_AARCH64_WINDOWS;
    uint32_t count = archive->members.length, keep = 0;
    if (!count) return;
    ImportPart *parts = arena_alloc(&scratch, sizeof *parts * count);
    for (uint32_t i = 0; i < count; i++) {
        const ArchiveMember *m = &archive->members.data[i];
        ImportPart *p = &parts[i];
        if (implib_is_record(m->data, m->length)) {
            if (implib_read(&p->record, m->data, m->length) ||
                p->record.pe32 != pe32 || p->record.arm64 != arm64) p->record.name = NULL;
        } else if (!pe32 && !arm64 && gnu_candidate(m)) {
            Object o;
            object_init(&o, &scratch);
            p->record.type = IMPLIB_DATA;
            if (!coff_read(&o, target, m->data, m->length, false) && gnu_part(p, &scratch, &o)) {
                if (p->from) map_put(&scratch, &links, p->from, strlen(p->from), i + 1);
            } else *p = (ImportPart){0};
            object_free(&o);
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        ImportPart *p = &parts[i];
        ImportRecord r = p->record;
        if (p->from) continue;
        if (!r.name) {
            archive->members.data[keep++] = archive->members.data[i];
            continue;
        }
        if (p->to) {
            uint32_t head = map_get(&links, p->to, strlen(p->to));
            const char *tail = head ? parts[head - 1].to : NULL;
            uint32_t name = tail ? map_get(&links, tail, strlen(tail)) : 0;
            if (!name || !parts[name - 1].record.dll_name) continue;
            r.dll_name = parts[name - 1].record.dll_name;
            r.name = arena_strndup(arena, r.name, strlen(r.name));
            if (r.export_name) r.export_name = arena_strndup(arena, r.export_name, r.export_name_length);
            r.dll_name = arena_strndup(arena, r.dll_name, strlen(r.dll_name));
        }
        MapSlot *slot = map_name(arena, &index->names, r.name);
        if (slot->value) continue;
        VECTOR_PUSH(arena, index->records, r);
        slot->value = index->records.length;
    }
    archive->members.length = keep;
    arena_free(&scratch);
}
