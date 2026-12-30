/* Link x86 PE executables and relocatable DLLs from COFF objects, static
 * libraries and DLL imports. PE32+ also supports unwind and TLS metadata. */
#ifndef PELINK_H
#define PELINK_H

#include "implib.h"
#include "link.h"

#define PELINK_NO_SLOT 0xffffffffu

/* A cross-file symbol from an object or an extracted archive member. */
typedef struct {
    const char *name;
    const char *alternate;
    bool defined, referenced, search_archive;
    uint32_t object_index, symbol_index; /* where the definition lives, when defined */
    uint64_t address;                    /* filled in by pe_linker_layout */
    uint64_t common_offset;              /* offset within .bss for a tentative definition */
} PeSymbol;

/* One Import Address Table slot and an optional function thunk. */
typedef struct {
    ImportRecord record;
    uint32_t dll_index, hint_name_offset;
    uint64_t iat_rva;    /* filled in by pe_linker_layout: this import's own IAT slot */
    uint64_t thunk_rva;  /* entry for references to the plain function name */
    bool needs_thunk;
} PeImport;

typedef struct {
    const char *name;
    uint32_t import_count, name_offset;
    size_t next_lookup; /* next entry in this DLL's import lookup table */
} PeDll;

typedef struct {
    const char *name;
    Map exports; /* Export name to name-table hint plus one. */
} PeDllExports;

typedef struct {
    LinkObjects objects;

    /* Each archive can mix COFF objects with Microsoft or GNU imports. */
    Archives archives;
    ImportIndex import_index;
    VECTOR(PeDllExports) libraries;

    Map symbol_names; /* bare name -> 1 + index into `symbols` (0 absent) */
    VECTOR(PeSymbol) symbols;

    Map import_names; /* bare (non-`__imp_`) imported name -> 1 + index into `imports` (0 absent) */
    VECTOR(PeImport) imports;
    Map dll_names; /* DLL name -> 1 + index into `dlls` (0 absent) */
    VECTOR(PeDll) dlls;
    IrTarget target;
    bool pe32, arm64, standalone;

    Arena *arena; /* for the PeLinker's own bookkeeping: symbols, maps, output sections */
    const char *error; /* set and left in place on the first fatal problem */
} PeLinker;

void pe_linker_init(PeLinker *linker, Arena *arena, IrTarget target);

/* Queue one COFF input and merge its global definitions. */
void pe_linker_add_object(PeLinker *linker, const char *name, const char *data, size_t length);

/* Queues a Microsoft .lib archive for static symbols and DLL imports. */
void pe_linker_add_archive(PeLinker *linker, const char *name, const char *data, size_t length);
void pe_linker_add_dll(PeLinker *linker, const char *name, const char *data, size_t length);
const char *pe_read_dll_exports(Map *exports, Arena *arena, const char *data, size_t length, bool pe32, bool arm64);

/* Pulls COFF members for unresolved globals and resolves DLL imports. The
 * layout also runs resolution with the entry symbol on the work list. */
void pe_linker_resolve(PeLinker *linker);

/* Emit a PE executable. The OS calls entry_symbol directly. */
const char *pe_linker_layout(PeLinker *linker, const char *entry_symbol, char **output,
                             size_t *output_length);
/* An optional entry_symbol implements the Windows DLL entry-point ABI. */
const char *pe_linker_layout_shared(PeLinker *linker, const char *library_name, const char *entry_symbol,
                                   char **output, size_t *output_length);

void pe_linker_free(PeLinker *linker);

#endif
