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
    return bytes_fit(length, 0, 4) && read_u16(data) == 0 && read_u16(data + 2) == IMPORT_OBJECT_HDR_SIG2;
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
