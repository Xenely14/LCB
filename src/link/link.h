/* ELF and Mach-O link inputs and global symbol resolution. Each layout
 * writes the target's image format after resolving objects and libraries. */
#ifndef LINK_H
#define LINK_H

#include "archive.h"
#include "object/object.h"
#include "shared.h"

#define LINK_NO_SLOT 0xffffffffu

typedef enum {
    GOT_ADDRESS, GOT_TPOFF, GOT_NEGATED_TPOFF, GOT_TLS_INDEX, GOT_TLSDESC, IPLT_STUB,
    LINK_SLOT_COUNT
} LinkSlot;

typedef struct {
    Object object;
    const char *name; /* for diagnostics: a file path or "archive(member)" */

    uint32_t *global_indices; /* one-based, zero for locals and unmerged COFF symbols */

    /* Final section index and address (RVA on PE, template offset for ELF TLS). */
    uint32_t *section_output;
    uint64_t *section_address;

    /* File-local symbols share no slots across objects. Allocate each
     * kind on first use and index it by the input symbol number. */
    uint32_t *local_slots[LINK_SLOT_COUNT];
} LinkObject;

typedef VECTOR(LinkObject) LinkObjects;

/* Input metadata and index maps share the link arena. Only the section
 * buffers have independent storage. */
const char *link_read_object(LinkObjects *objects, Arena *arena, IrTarget target,
                             const char *name, const char *data, size_t length);
void link_free_objects(LinkObjects *objects);
bool link_is_code(const LinkObjects *objects, uint32_t object_index, uint32_t symbol_index);

static inline bool link_section_discarded(const Object *object, uint32_t section) {
    return section < object->sections.length && (object->sections.data[section].flags & OBJ_SECTION_DISCARDED);
}

/* A cross-file symbol. Objects and archives have priority over shared
 * libraries. COPY defines storage locally for data supplied by a DSO. */
typedef struct GlobalSymbol {
    const char *name;
    enum { GSYM_UNDEFINED, GSYM_DEFINED, GSYM_COMMON, GSYM_DYNAMIC, GSYM_COPY } kind;
    bool weak;
    bool strong_reference; /* at least one undefined declaration requires the symbol */
    bool function;
    bool ifunc;
    bool hidden, protected_definition;
    bool synthetic; /* the linker's own (e.g. _GLOBAL_OFFSET_TABLE_, _end): address/is_tls are already final */
    bool referenced; /* some kept relocation actually targets this symbol (see discover_got_iplt) */
    bool imported_by_library;
    uint32_t object_index, symbol_index; /* GSYM_DEFINED: where the definition lives */
    uint64_t storage_size, storage_align; /* common definitions and copyable dynamic data */
    uint32_t shared_library_index, shared_symbol_index;
    uint32_t copy_leader; /* symbol whose storage serves this copy and its aliases */

    /* Filled in by linker_layout. */
    uint64_t address;
    bool is_tls;
    int64_t tls_offset; /* valid when is_tls: the signed, local-exec thread-pointer offset */
    uint32_t slots[LINK_SLOT_COUNT]; /* LINK_NO_SLOT until assigned */
    uint32_t dyn_plt_stub; /* a .plt jump-through-GOT stub for a call to a GSYM_DYNAMIC function, or LINK_NO_SLOT */
    uint32_t dynamic_index; /* .dynsym index, with zero reserved */
} GlobalSymbol;

uint32_t *linker_local_slot(LinkObject *object, uint32_t symbol, LinkSlot kind);

typedef struct {
    LinkObjects objects; /* every live input: given directly, or pulled from an archive */

    /* Archives given on the link line, searched lazily and repeatedly for
     * whichever of their members still-undefined symbols need. */
    Archives archives;

    /* Shared libraries supply definitions and load-time dependencies.
     * ELF libraries marked AS_NEEDED must resolve a strong reference. */
    VECTOR(SharedLibrary) shared_libraries;

    /* name -> 1 + index into `globals` (0 absent), the project's own string->int map */
    Map global_names;
    VECTOR(GlobalSymbol) globals;
    Map comdat_groups; /* ELF group signature -> 1 + index of the selected object */

    bool macho_arm64, standalone;
    IrTarget target;
    Arena *arena; /* for the Linker's own bookkeeping: globals, maps, output sections */
    const char *error; /* set and left in place on the first fatal problem */
} Linker;

GlobalSymbol *linker_global(Linker *linker, const char *name); /* Find or create. */
GlobalSymbol *linker_lookup(Linker *linker, const char *name);

static inline GlobalSymbol *linker_symbol(const Linker *linker, const LinkObject *input, uint32_t symbol) {
    uint32_t index = input->global_indices[symbol];
    return index ? &linker->globals.data[index - 1] : NULL;
}

void linker_init(Linker *linker, Arena *arena, IrTarget target);

void linker_add_start(Linker *linker, const char *entry_symbol);
void linker_add_object(Linker *linker, const char *name, const char *data, size_t length);
/* Reads an archive (not yet parsed member by member): its members are pulled
 * in lazily, during linker_resolve, only as needed. */
void linker_add_archive(Linker *linker, const char *name, const char *data, size_t length);

/* The loader name is the ELF SONAME (or filename) or Mach-O install name.
 * Objects and archives have priority over shared libraries. */
void linker_add_shared(Linker *linker, const char *name, const char *data, size_t length, bool as_needed);
const char *linker_resolve_image(Linker *linker, const char *entry_symbol);
void linker_select_copy_aliases(Linker *linker);

/* Repeatedly pulls in archive members until every reachable undefined symbol
 * is resolved or genuinely has no definition anywhere. Does not itself fail
 * on a leftover undefined strong symbol -- that is linker_layout's job, once
 * dead code (never pulled in) can no longer hide the question. */
void linker_resolve(Linker *linker);

/* Emit an ELF executable, or a shared object when entry_symbol is NULL. */
const char *linker_layout(Linker *linker, const char *entry_symbol, char **output, size_t *output_length);

/* Emits a Mach-O executable from object files and dylib exports. */
const char *macho_linker_layout(Linker *linker, const char *entry_symbol, char **output,
                                size_t *output_length);
const char *macho_linker_layout_shared(Linker *linker, const char *file_name, char **output, size_t *output_length);

const char *link_arm64_stub(char *bytes, uint64_t place, uint64_t slot, bool elf);
/* value includes the addend. GOT references pass the slot address. */
const char *link_arm64_relocate(Buffer *output, size_t offset, const ObjReloc *reloc,
                                uint64_t value, uint64_t place, bool undefined_weak);

void linker_free(Linker *linker);

#endif
