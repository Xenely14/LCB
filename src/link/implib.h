/* Reading a Microsoft import-library "short import" record -- the compact
 * stand-in lib.exe/dlltool write, instead of a real compiled object, for
 * every symbol a .lib re-exports from a DLL. These sit as ordinary members
 * of an otherwise plain Unix ar archive (see archive.h: found by scanning,
 * not through either of the archive's own "/" linker-member indexes),
 * side by side with real COFF object members in the same file.
 *
 * One record names both the DLL to import from and the symbol within it.
 * An imported function can be called through its __imp_ slot or through
 * a thunk bearing its plain name. */
#ifndef IMPLIB_H
#define IMPLIB_H

#include "ir/ir.h"

enum {
    IMPLIB_CODE = 0, /* IMPORT_OBJECT_CODE: a function */
    IMPLIB_DATA = 1, /* IMPORT_OBJECT_DATA: a variable */
    IMPLIB_CONST = 2, /* IMPORT_OBJECT_CONST: treated the same as IMPLIB_DATA here */
    IMPLIB_UNTYPED = 3 /* a named export read directly from a DLL */
};

typedef struct {
    const char *name;     /* the COFF symbol name without __imp_ */
    const char *dll_name; /* exactly as the record spells it, e.g. "KERNEL32.dll" */
    const char *export_name;
    size_t export_name_length; /* the loader name may be a substring of the COFF name */
    uint16_t ordinal_or_hint; /* an ordinal if by_ordinal, otherwise a search hint only */
    bool by_ordinal;          /* import by ordinal_or_hint alone; name is a record label only */
    bool pe32;
    bool arm64;
    uint8_t type;             /* one of the IMPLIB_* constants above */
} ImportRecord;

/* True if an archive member's bytes open with a short-import record's own
 * distinguishing header: Sig1 == 0, Sig2 == 0xffff, a combination no real
 * COFF object can produce (a real object's first two bytes are its
 * IMAGE_FILE_HEADER's Machine field, never zero for a machine type this
 * project reads). This, not the member's name or position in the archive,
 * is how the two kinds of member are told apart -- check it before trying
 * coff_read on a member that might instead be one of these. */
bool implib_is_record(const char *data, size_t length);

/* Parses one short-import record -- the whole of a single archive member
 * implib_is_record has already confirmed is one -- into `record`,
 * borrowing strings from `data`. NULL on success; otherwise a diagnostic. */
const char *implib_read(ImportRecord *record, const char *data, size_t length);

#endif
