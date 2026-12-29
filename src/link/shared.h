/* Export information read from ELF shared objects, Mach-O dylibs and TAPI stubs. */
#ifndef SHARED_H
#define SHARED_H

#include "ir/ir.h"

typedef struct {
    const char *name;
    bool function; /* STT_FUNC, so a reference to it needs a PLT stub, not just a GOT slot */
    bool weak;
    bool tls;
    uint32_t copy_align;
    uint64_t copy_size; /* zero unless an executable may copy this ELF data symbol */
    uint64_t copy_address; /* identifies aliases within the defining DSO */
} SharedSymbol;

typedef struct {
    const char *soname;        /* ELF SONAME or Mach-O install name */
    VECTOR(SharedSymbol) symbols; /* every defined, default-visibility, global-or-weak dynamic symbol */
    VECTOR(const char *) imports; /* undefined ELF dynamic symbols */
    uint32_t current_version, compatibility_version; /* Mach-O dylib load command */
    uint16_t elf_machine;
    bool as_needed;
} SharedLibrary;

/* Read an ELF shared object's SONAME, imports and exports from PT_DYNAMIC.
 * Either DT_HASH or DT_GNU_HASH provides the dynamic symbol table length.
 * Imports are resolved by unversioned name. Returns NULL or a diagnostic. */
const char *shared_library_read(SharedLibrary *library, Arena *arena, const char *data, size_t length,
                                const char *fallback_name);

bool macho_is_dylib(const char *data, size_t length);
const char *macho_dylib_read(SharedLibrary *library, Arena *arena, const char *data, size_t length, bool arm64);
const char *macho_tbd_read(SharedLibrary *library, Arena *arena, const char *data, size_t length, bool arm64);

#endif
