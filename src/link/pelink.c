/* Link COFF objects, static libraries and DLL imports into PE images. */
#include <stdlib.h>
#include <string.h>

#include "object/bytes.h"
#include "pelink.h"

enum {
    IMAGE_SCN_CNT_CODE = 0x00000020,
    IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040,
    IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080,
    IMAGE_SCN_MEM_DISCARDABLE = 0x02000000,
    IMAGE_SCN_MEM_EXECUTE = 0x20000000,
    IMAGE_SCN_MEM_READ = 0x40000000,

    IMAGE_FILE_MACHINE_I386 = 0x014c,
    IMAGE_FILE_MACHINE_AMD64 = 0x8664,
    IMAGE_FILE_MACHINE_ARM64 = 0xaa64,
    IMAGE_SUBSYSTEM_WINDOWS_GUI = 2,
    IMAGE_SUBSYSTEM_WINDOWS_CUI = 3,
    IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE = 0x0040,
    IMAGE_DLLCHARACTERISTICS_NX_COMPAT = 0x0100,

    PE_DOS_SIZE = 64,
    PE_OPTIONAL_OFFSET = PE_DOS_SIZE + 4 + 20, /* Signature and COFF file header. */
    PE_SECTION_HEADER_SIZE = 40,
    PE_DIRECTORY_COUNT = 16,
    PE_SECTION_ALIGN = 0x1000,
    PE_FILE_ALIGN = 0x200,
    PE_RUNTIME_FUNCTION_SIZE = 12,
    PE_EXPORT_DIRECTORY_SIZE = 40,
    PE32_LOAD_CONFIG_SIZE = 72,
    PE_IMPORT_DESCRIPTOR_SIZE = 20,
    PE32_SECURITY_COOKIE = 60,
    PE32_SEH_TABLE = 64,
    PE_BASE_HIGHLOW = 3,
    PE_BASE_DIR64 = 10
};
#define IMAGE_SCN_MEM_WRITE 0x80000000u
#define PE_IMAGE_BASE 0x140000000ull
#define PE_DLL_BASE 0x180000000ull

/* ---------------- PE layout ---------------- */

static unsigned pe_pointer_size(const PeLinker *linker) { return linker->pe32 ? 4 : 8; }

static unsigned pe_runtime_function_size(const PeLinker *linker) {
    return linker->arm64 ? 8 : PE_RUNTIME_FUNCTION_SIZE;
}
static unsigned pe_tls_directory_size(const PeLinker *linker) { return 4 * pe_pointer_size(linker) + 8; }
static const char *pe_tls_index_name(const PeLinker *linker) { return linker->pe32 ? "__tls_index" : "_tls_index"; }

static void write_pe_pointer(const PeLinker *linker, Buffer *buffer, size_t offset, uint64_t value) {
    if (linker->pe32) write_u32_at(buffer, offset, (uint32_t)value);
    else write_u64_at(buffer, offset, value);
}

/* ---------------- init / add / free ---------------- */

void pe_linker_init(PeLinker *linker, Arena *arena, IrTarget target) {
    memset(linker, 0, sizeof *linker);
    linker->arena = arena;
    linker->target = target;
    linker->pe32 = ir_target_is_win32(target);
    linker->arm64 = target == IR_TARGET_AARCH64_WINDOWS;
}

static PeSymbol *pe_symbol_find_or_create(PeLinker *linker, const char *name) {
    MapSlot *slot = map_name(linker->arena, &linker->symbol_names, name);
    if (!slot->value) {
        PeSymbol symbol = {.name = name};
        VECTOR_PUSH(linker->arena, linker->symbols, symbol);
        slot->value = linker->symbols.length;
    }
    return &linker->symbols.data[slot->value - 1];
}

static const PeSymbol *pe_symbol_lookup(const PeLinker *linker, const char *name) {
    uint32_t found = map_get(&linker->symbol_names, name, strlen(name));
    return found ? &linker->symbols.data[found - 1] : NULL;
}

static bool request_definition(PeLinker *linker, PeSymbol *symbol) {
    if (symbol->search_archive) return false;
    symbol->referenced = symbol->search_archive = true;
    if (!symbol->defined) ar_request(&linker->archives, symbol->name);
    return true;
}

static uint32_t require_symbol(PeLinker *linker, const char *name, bool search_archive) {
    PeSymbol *symbol = pe_symbol_find_or_create(linker, name);
    if (search_archive) request_definition(linker, symbol);
    else symbol->referenced = true;
    return (uint32_t)(symbol - linker->symbols.data) + 1;
}

static void report_unresolved(PeLinker *linker, const char *name, bool import) {
    linker->error = arena_printf(linker->arena, "unresolved PE %s %s", import ? "import" : "symbol", name);
}

static uint64_t contribution_size(const ObjSection *s) {
    return s->flags & OBJ_SECTION_NOBITS ? s->nobits_size : s->data.length;
}

static const char *select_comdats(PeLinker *linker, Object *object) {
    uint32_t index;
    for (index = 0; index < object->sections.length; index++) {
        ObjSection *section = &object->sections.data[index];
        const ObjComdat *comdat = section->comdat;
        const PeSymbol *kept;
        const Object *previous;
        uint32_t previous_section;
        if (!comdat || !comdat->key ||
            (comdat->selection != OBJ_COMDAT_ANY && comdat->selection != OBJ_COMDAT_SAME_SIZE)) continue;
        kept = pe_symbol_lookup(linker, comdat->key);
        if (!kept || !kept->defined) continue;
        previous = &linker->objects.data[kept->object_index].object;
        previous_section = previous->symbols.data[kept->symbol_index].section;
        if (previous_section < previous->sections.length) {
            const ObjSection *prior = &previous->sections.data[previous_section];
            const ObjComdat *other = prior->comdat;
            if (!other || other->selection != comdat->selection || !other->key || strcmp(other->key, comdat->key)) continue;
            if (comdat->selection == OBJ_COMDAT_SAME_SIZE && contribution_size(section) != contribution_size(prior))
                return arena_printf(linker->arena, "COMDAT size mismatch for %s", comdat->key);
            section->flags |= OBJ_SECTION_DISCARDED;
        }
    }
    for (index = 0; index < object->sections.length; index++) {
        ObjSection *section = &object->sections.data[index];
        const ObjSection *parent = section;
        uint32_t remaining = object->sections.length;
        if (!section->comdat || section->comdat->selection != OBJ_COMDAT_ASSOCIATIVE) continue;
        do {
            if (!remaining--) return "cyclic associative COMDAT";
            parent = &object->sections.data[parent->comdat->parent];
            if (!parent->comdat) return "associative COMDAT parent is not a COMDAT";
        } while (parent->comdat->selection == OBJ_COMDAT_ASSOCIATIVE);
        section->flags |= parent->flags & OBJ_SECTION_DISCARDED;
    }
    return NULL;
}

/* MinGW omits the leading underscore in i386 export requests, including
 * stdcall names. Check the defining object, since a DLL can mix both ABIs
 * and a single object can export both foo and _foo. */
static bool mingw_exports(const PeLinker *linker, uint32_t object_index) {
    const Object *object = &linker->objects.data[object_index].object;
    for (uint32_t index = 0; index < object->exports.length; index++) {
        const ObjAlias *request = &object->exports.data[index];
        const char *name = request->name;
        if (request->target || name[0] == '@' || name[0] == '?') continue;
        const PeSymbol *direct = pe_symbol_lookup(linker, name);
        const PeSymbol *prefixed = pe_symbol_lookup(linker, arena_concat(linker->arena, "_", name));
        bool msvc = direct && direct->defined && direct->object_index == object_index;
        bool mingw = prefixed && prefixed->defined && prefixed->object_index == object_index;
        if (msvc != mingw) return mingw;
    }
    return linker->target == IR_TARGET_X86_32_WINDOWS_GNU;
}

/* Fold an object's global symbols into the cross-file symbol table. */
static void merge_object_symbols(PeLinker *linker, uint32_t object_index) {
    LinkObject *input = &linker->objects.data[object_index];
    Object *object = &input->object;
    uint32_t symbol_index, section_index;
    for (symbol_index = 0; symbol_index < object->symbols.length; symbol_index++) {
        ObjSymbol *obj_symbol = &object->symbols.data[symbol_index];
        PeSymbol *symbol;
        if (!(obj_symbol->flags & OBJ_SYMBOL_GLOBAL)) continue;
        if (obj_symbol->section == OBJ_UNDEF) continue;
        if (obj_symbol->section < object->sections.length &&
            (object->sections.data[obj_symbol->section].flags & OBJ_SECTION_DISCARDED)) continue;
        symbol = pe_symbol_find_or_create(linker, obj_symbol->name);
        input->global_indices[symbol_index] = (uint32_t)(symbol - linker->symbols.data) + 1;
        if (symbol->defined) {
            const LinkObject *previous = &linker->objects.data[symbol->object_index];
            const ObjSymbol *old = &previous->object.symbols.data[symbol->symbol_index];
            /* MinGW can emit the same absolute weak fallback in several objects. */
            if (obj_symbol->section == OBJ_ABS && old->section == OBJ_ABS && old->offset == obj_symbol->offset) continue;
            if (obj_symbol->section == OBJ_COMMON) {
                if (old->section != OBJ_COMMON || old->size >= obj_symbol->size) continue;
            } else if (old->section != OBJ_COMMON) {
                linker->error = arena_printf(linker->arena, "multiple definitions of PE symbol `%s' in %s and %s",
                                             symbol->name, previous->name, input->name);
                return;
            }
        }
        symbol->defined = true;
        symbol->object_index = object_index;
        symbol->symbol_index = symbol_index;
    }
    for (section_index = 0; section_index < object->sections.length; section_index++) {
        const ObjSection *section = &object->sections.data[section_index];
        uint32_t relocation;
        if (section->flags & OBJ_SECTION_DISCARDED) continue;
        for (relocation = 0; relocation < section->relocs.length; relocation++) {
            uint32_t index = section->relocs.data[relocation].symbol;
            const ObjSymbol *symbol = &object->symbols.data[index];
            if (!input->global_indices[index] && (symbol->flags & OBJ_SYMBOL_GLOBAL) && symbol->section == OBJ_UNDEF)
                input->global_indices[index] = require_symbol(linker, symbol->name,
                                                              !(symbol->flags & OBJ_SYMBOL_NO_ARCHIVE_SEARCH));
        }
    }
    bool mingw = linker->pe32 && mingw_exports(linker, object_index);
    for (symbol_index = 0; symbol_index < object->exports.length; symbol_index++) {
        ObjAlias *request = &object->exports.data[symbol_index];
        const char *name = request->name;
        if (!request->target) {
            request->target = name;
            if (mingw && *name != '@' && *name != '?') request->target = arena_concat(linker->arena, "_", name);
        }
        if (linker->pe32 && !mingw && *name == '_' && name[1] && !strchr(name, '@')) request->name++;
        require_symbol(linker, request->target, true);
    }
    for (symbol_index = 0; symbol_index < object->forced_symbols.length; symbol_index++)
        require_symbol(linker, object->forced_symbols.data[symbol_index], true);
    for (symbol_index = 0; symbol_index < object->safe_handlers.length; symbol_index++) {
        uint32_t index = object->safe_handlers.data[symbol_index];
        const ObjSymbol *handler = &object->symbols.data[index];
        if ((handler->flags & OBJ_SYMBOL_GLOBAL) && handler->section == OBJ_UNDEF)
            input->global_indices[index] = require_symbol(linker, handler->name, true);
    }
    for (symbol_index = 0; symbol_index < object->aliases.length; symbol_index++) {
        const ObjAlias *alias = &object->aliases.data[symbol_index];
        PeSymbol *symbol = pe_symbol_find_or_create(linker, alias->name);
        if (!symbol->alternate) symbol->alternate = alias->target;
    }
}

void pe_linker_add_object(PeLinker *linker, const char *name, const char *data, size_t length) {
    if (linker->error) return;
    linker->error = link_read_object(&linker->objects, linker->arena, linker->target, name, data, length);
    if (linker->error) return;
    uint32_t index = linker->objects.length - 1;
    linker->error = select_comdats(linker, &linker->objects.data[index].object);
    if (!linker->error) merge_object_symbols(linker, index);
}

void pe_linker_add_archive(PeLinker *linker, const char *name, const char *data, size_t length) {
    if (!linker->error) linker->error = ar_add(&linker->archives, linker->arena, name, data, length);
    if (linker->error) return;
    Archive *archive = &linker->archives.inputs.data[linker->archives.inputs.length - 1];
    implib_index(&linker->import_index, archive, linker->target);
}

void pe_linker_add_dll(PeLinker *linker, const char *name, const char *data, size_t length) {
    PeDllExports library = {0};
    if (linker->error) return;
    linker->error = pe_read_dll_exports(&library.exports, linker->arena, data, length, linker->pe32, linker->arm64);
    if (linker->error) return;
    library.name = arena_strndup(linker->arena, name, strlen(name));
    VECTOR_PUSH(linker->arena, linker->libraries, library);
}

/* The MinGW CRT iterates a pointer list between -1 and NULL sentinels.
 * The empty definitions in libgcc are fallbacks for non-collecting linkers. */
static int startup_list(const char *name) {
    if (*name != '_') return -1;
    if (!strncmp(name, "___", 3)) name++;
    if (!strcmp(name, "__CTOR_LIST__")) return 0;
    if (!strcmp(name, "__DTOR_LIST__")) return 1;
    return -1;
}

static bool pe_definition_needed(void *context, const char *name, const char *comdat) {
    (void)comdat;
    if (startup_list(name) >= 0) return false;
    /* MinGW runtime helpers can define __imp_ variables in ordinary .data. */
    const PeSymbol *requested = pe_symbol_lookup(context, name);
    return requested && requested->search_archive && !requested->defined;
}

static bool pe_pull_member(void *context, const char *archive, const ArchiveMember *member) {
    PeLinker *linker = context;
    const char *name = ar_member_name(linker->arena, archive, member);
    pe_linker_add_object(linker, name, member->data, member->length);
    if (linker->error) linker->error = arena_printf(linker->arena, "%s: %s", name, linker->error);
    return !linker->error;
}

static PeDll *dll_find_or_create(PeLinker *linker, const char *name) {
    MapSlot *slot = map_name(linker->arena, &linker->dll_names, name);
    if (!slot->value) {
        PeDll dll = {.name = name};
        VECTOR_PUSH(linker->arena, linker->dlls, dll);
        slot->value = linker->dlls.length;
    }
    return &linker->dlls.data[slot->value - 1];
}

static bool find_import_record(const PeLinker *linker, const ImportIndex *index,
                               const char *bare_name, ImportRecord *out) {
    size_t length = strlen(bare_name);
    uint32_t library_index, record_index = map_get(&index->names, bare_name, length);
    if (record_index) {
        *out = index->records.data[record_index - 1];
        return true;
    }
    typedef struct { const char *name; size_t length; } Candidate;
    Candidate names[3] = {{bare_name, length}};
    uint32_t count = 1;
    if (linker->pe32 && (*bare_name == '_' || *bare_name == '@')) {
        Candidate plain = {bare_name + 1, strcspn(bare_name + 1, "@")};
        if (*bare_name == '_' && plain.length == length - 1) {
            /* The cdecl reference _foo wants foo even if the DLL also exports _foo. */
            names[count++] = names[0];
            names[0] = plain;
        } else {
            /* MSVC _foo@4, MinGW foo@4, then an undecorated system export. */
            if (*bare_name == '_') names[count++] = (Candidate){bare_name + 1, length - 1};
            names[count++] = plain;
        }
    }
    for (library_index = 0; library_index < linker->libraries.length; library_index++) {
        const PeDllExports *library = &linker->libraries.data[library_index];
        for (uint32_t choice = 0; choice < count; choice++) {
            Candidate candidate = names[choice];
            uint32_t found = map_get(&library->exports, candidate.name, candidate.length);
            if (!found) continue;
            *out = (ImportRecord){.name = bare_name, .dll_name = library->name,
                                  .export_name = candidate.name, .export_name_length = candidate.length,
                                  .ordinal_or_hint = (uint16_t)(found - 1), .type = IMPLIB_UNTYPED,
                                  .pe32 = linker->pe32, .arm64 = linker->arm64};
            return true;
        }
    }
    return false;
}

static bool queue_alternates(void *context) {
    PeLinker *linker = context;
    bool queued = false;
    for (uint32_t index = 0; index < linker->symbols.length; index++) {
        const PeSymbol *symbol = &linker->symbols.data[index];
        if (!symbol->referenced || symbol->defined || !symbol->alternate) continue;
        PeSymbol *alternate = pe_symbol_find_or_create(linker, symbol->alternate);
        queued |= request_definition(linker, alternate);
    }
    return queued;
}

void pe_linker_resolve(PeLinker *linker) {
    uint32_t symbol_index;
    if (linker->error) return;
    ArchiveResolver resolver = {linker, pe_definition_needed, pe_pull_member, queue_alternates};
    ar_pull(&linker->archives, linker->target, &resolver);
    for (symbol_index = 0; symbol_index < linker->symbols.length && !linker->error; symbol_index++) {
        const PeSymbol *symbol = &linker->symbols.data[symbol_index];
        const char *bare_name;
        uint32_t found;
        bool indirect = !strncmp(symbol->name, "__imp_", 6);
        if (symbol->defined || !symbol->search_archive) continue;
        bare_name = symbol->name + (indirect ? 6 : 0);
        found = map_get(&linker->import_names, bare_name, strlen(bare_name));
        if (!found) {
            ImportRecord record;
            PeDll *dll;
            PeImport import = {0};
            if (!find_import_record(linker, &linker->import_index, bare_name, &record)) {
                if (indirect && !symbol->alternate) report_unresolved(linker, bare_name, true);
                continue;
            }
            if (!indirect && record.type != IMPLIB_CODE) continue;
            dll = dll_find_or_create(linker, record.dll_name);
            import.record = record;
            import.dll_index = (uint32_t)(dll - linker->dlls.data);
            VECTOR_PUSH(linker->arena, linker->imports, import);
            found = linker->imports.length;
            dll->import_count++;
            map_put(linker->arena, &linker->import_names, bare_name, strlen(bare_name), found);
        }
        if (!indirect && linker->imports.data[found - 1].record.type == IMPLIB_CODE)
            linker->imports.data[found - 1].needs_thunk = true;
    }
}

void pe_linker_free(PeLinker *linker) {
    link_free_objects(&linker->objects);
}

/* ---------------- layout ---------------- */

typedef struct {
    const char *name;
    uint32_t characteristics;
    uint32_t align;
    bool nobits;
    Buffer bytes;       /* malloc memory; empty and ignored when nobits */
    uint64_t nobits_size;
    uint64_t rva;
    uint64_t file_offset;
    uint64_t raw_size;  /* file size, FileAlignment-rounded; 0 when nobits */
} PeSection;

static uint64_t pe_virtual_size(const PeSection *section) {
    uint64_t size = section->nobits ? section->nobits_size : section->bytes.length;
    /* A retained section needs a nonzero mapped size, even if it has no bytes. */
    return size ? size : 1;
}

typedef struct {
    const char *name;
    const PeSymbol *definition;
} PeExport;

typedef struct {
    const char *name;
    uint32_t object, section;
} PeContribution;

typedef struct {
    PeLinker *linker;
    VECTOR(PeSection) sections;
    VECTOR(PeExport) exports;
    VECTOR(PeContribution) callbacks;
    VECTOR(uint32_t) base_relocations;
    const char *library_name;
    uint64_t image_base, header_size, file_size;
    const PeSymbol *entry;
    uint32_t idata_section, thunk_section;
    size_t import_offset, import_size, iat_offset, iat_size;
    uint32_t pdata_section, edata_section, reloc_section, common_section;
    size_t pdata_size;
    bool relocatable_image;
    uint32_t tls_section, tls_index_section, tls_directory_section;
    uint64_t tls_index_offset, tls_directory_offset;
    const PeSymbol *tls_index_symbol, *tls_directory_symbol;
    uint32_t safe_seh_section, safe_handler_count, load_config_section, load_config_size;
    uint64_t safe_seh_offset, load_config_offset;
    bool supplied_load_config;
    uint32_t startup[2]; /* one-based output section numbers for .ctors and .dtors */
} PeLayout;

typedef struct {
    uint64_t value, section_rva;
    bool absolute; /* An OBJ_ABS value already has its final address. */
} PeAddress;

static PeSection *pe_out_section(PeLayout *layout, const char *name, uint32_t characteristics, uint32_t align) {
    uint32_t index;
    PeSection section;
    for (index = 0; index < layout->sections.length; index++)
        if (!strcmp(layout->sections.data[index].name, name)) {
            layout->sections.data[index].characteristics |= characteristics;
            if (align > layout->sections.data[index].align) layout->sections.data[index].align = align;
            return &layout->sections.data[index];
        }
    memset(&section, 0, sizeof section);
    section.name = name;
    section.characteristics = characteristics;
    section.align = align ? align : 1;
    VECTOR_PUSH(layout->linker->arena, layout->sections, section);
    return &layout->sections.data[layout->sections.length - 1];
}

static void materialize_zeros(PeSection *section) {
    if (!section->nobits) return;
    buffer_zero(&section->bytes, (size_t)section->nobits_size);
    section->nobits_size = 0;
    section->nobits = false;
}

static int compare_contributions(const void *left, const void *right) {
    const PeContribution *first = left, *second = right;
    int order = strcmp(first->name, second->name);
    if (order) return order;
    if (first->object != second->object) return first->object < second->object ? -1 : 1;
    return (first->section > second->section) - (first->section < second->section);
}

/* GCC emits both .text$foo and .text.startup.foo, including matching
 * unwind records. Group those before the PE section name is truncated. */
static const char *output_name(Arena *arena, const char *name) {
    static const char *const groups[] = {
        ".text", ".pdata", ".xdata", ".ctors", ".dtors", ".data", ".rdata", ".bss"
    };
    const char *suffix = strchr(name, '$');
    for (size_t i = 0; i < sizeof groups / sizeof *groups; i++) {
        size_t n = strlen(groups[i]);
        if (!strncmp(name, groups[i], n) && (name[n] == '.' || name[n] == '$')) return groups[i];
    }
    return suffix ? arena_strndup(arena, name, (size_t)(suffix - name)) : name;
}

/* COFF orders contributions by the full name and drops the $ suffix from
 * the output name. Record each contribution's local offset for its fixups. */
static const char *merge_sections(PeLayout *layout) {
    VECTOR(PeContribution) inputs = {0};
    uint32_t object_index, index;
    unsigned width = pe_pointer_size(layout->linker);
    for (index = 0; index < layout->linker->symbols.length; index++) {
        const PeSymbol *sym = &layout->linker->symbols.data[index];
        int list = startup_list(sym->name);
        if (list < 0 || !sym->referenced || sym->defined || layout->startup[list]) continue;
        PeSection *out = pe_out_section(layout, list ? ".dtors" : ".ctors",
                                       IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, width);
        layout->startup[list] = layout->sections.length;
        buffer_zero(&out->bytes, width);
        write_pe_pointer(layout->linker, &out->bytes, 0, UINT64_MAX);
    }
    for (object_index = 0; object_index < layout->linker->objects.length; object_index++) {
        LinkObject *link_object = &layout->linker->objects.data[object_index];
        Object *object = &link_object->object;
        uint32_t section_index;
        for (section_index = 0; section_index < object->sections.length; section_index++) {
            const ObjSection *section = &object->sections.data[section_index];
            PeContribution input = {section->name, object_index, section_index};
            if (section->flags & OBJ_SECTION_DISCARDED) {
                link_object->section_output[section_index] = PELINK_NO_SLOT;
                continue;
            }
            VECTOR_PUSH(layout->linker->arena, inputs, input);
        }
    }
    if (inputs.length) qsort(inputs.data, inputs.length, sizeof *inputs.data, compare_contributions);
    for (index = 0; index < inputs.length; index++) {
        PeContribution input = inputs.data[index];
        LinkObject *link_object = &layout->linker->objects.data[input.object];
        const ObjSection *section = &link_object->object.sections.data[input.section];
        const char *name = section->name;
        const char *group = output_name(layout->linker->arena, name);
        uint32_t characteristics;
        PeSection *out;
        bool pdata = !strcmp(group, ".pdata");
        bool tls = (section->flags & OBJ_SECTION_TLS) != 0;
        bool nobits = (section->flags & OBJ_SECTION_NOBITS) != 0;
        if (layout->linker->pe32 && pdata) return "PE32 exception metadata is not supported yet";
        if ((layout->library_name && coff_section_named(name, ".edata")) ||
            (layout->relocatable_image && coff_section_named(name, ".reloc")))
            return layout->library_name ? "a PE DLL input uses a reserved loader section"
                                        : "a PE executable input uses a reserved loader section";
        /* Synthesize a callback list only when the input has no TLS directory. */
        if (!layout->tls_directory_symbol && !strncmp(name, ".CRT$XL", 7) &&
            strcmp(name, ".CRT$XLA") > 0 && strcmp(name, ".CRT$XLZ") < 0) {
            uint32_t relocation;
            uint8_t kind = layout->linker->pe32 ? OBJ_REL_ABS32 : OBJ_REL_ABS64;
            if (nobits || section->data.length % width || section->relocs.length != section->data.length / width)
                return "invalid PE TLS callback section";
            for (relocation = 0; relocation < section->relocs.length; relocation++) {
                const ObjReloc *item = &section->relocs.data[relocation];
                if (item->kind != kind || item->offset % width)
                    return "invalid PE TLS callback relocation";
            }
            VECTOR_PUSH(layout->linker->arena, layout->callbacks, input);
            continue;
        }
        if (pdata && (nobits || section->data.length % pe_runtime_function_size(layout->linker)))
            return "invalid PE runtime function table";
        name = tls ? ".tls" : group;
        characteristics = IMAGE_SCN_MEM_READ;
        if (section->flags & OBJ_SECTION_EXEC) characteristics |= IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_CNT_CODE;
        else characteristics |= nobits && !tls ? IMAGE_SCN_CNT_UNINITIALIZED_DATA : IMAGE_SCN_CNT_INITIALIZED_DATA;
        if (section->flags & OBJ_SECTION_WRITE) characteristics |= IMAGE_SCN_MEM_WRITE;
        out = pe_out_section(layout, name, characteristics, section->align);
        if (!nobits || tls) materialize_zeros(out);
        else if (!out->bytes.length) out->nobits = true;
        link_object->section_output[input.section] = (uint32_t)(out - layout->sections.data);
        if (pdata) layout->pdata_section = link_object->section_output[input.section];
        if (tls) layout->tls_section = link_object->section_output[input.section];
        if (out->nobits) {
            out->nobits_size = round_up(out->nobits_size, section->align);
            link_object->section_address[input.section] = out->nobits_size;
            out->nobits_size += section->nobits_size;
        } else {
            /* The exception directory is a packed array of DWORD triples. */
            bool list = layout->startup[0] == link_object->section_output[input.section] + 1 ||
                        layout->startup[1] == link_object->section_output[input.section] + 1;
            if (list && section->data.length % width) return "invalid PE startup list";
            if (!pdata && !list)
                buffer_align(&out->bytes, section->align);
            link_object->section_address[input.section] = out->bytes.length;
            if (nobits) buffer_zero(&out->bytes, (size_t)section->nobits_size);
            else buffer_put(&out->bytes, section->data.data, section->data.length);
        }
    }
    for (index = 0; index < 2; index++)
        if (layout->startup[index]) buffer_zero(&layout->sections.data[layout->startup[index] - 1].bytes, width);
    return NULL;
}

/* Place tentative definitions after the ordinary contributions to .bss. */
static void allocate_common_symbols(PeLayout *layout) {
    uint32_t index;
    uint64_t cursor = 0;
    PeSection *bss = NULL;
    for (index = 0; index < layout->linker->symbols.length; index++) {
        PeSymbol *symbol = &layout->linker->symbols.data[index];
        const Object *object;
        const ObjSymbol *obj_symbol;
        if (!symbol->defined) continue;
        object = &layout->linker->objects.data[symbol->object_index].object;
        obj_symbol = &object->symbols.data[symbol->symbol_index];
        if (obj_symbol->section != OBJ_COMMON) continue;
        if (!bss) {
            bss = pe_out_section(layout, ".bss",
                                 IMAGE_SCN_CNT_UNINITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE, 1);
            if (!bss->bytes.length) bss->nobits = true;
            cursor = bss->nobits ? bss->nobits_size : bss->bytes.length;
            layout->common_section = (uint32_t)(bss - layout->sections.data);
        }
        if (obj_symbol->offset > bss->align) bss->align = (uint32_t)obj_symbol->offset;
        symbol->common_offset = round_up(cursor, obj_symbol->offset);
        cursor = symbol->common_offset + obj_symbol->size;
    }
    if (!bss) return;
    if (bss->nobits) bss->nobits_size = cursor;
    else buffer_zero(&bss->bytes, (size_t)cursor - bss->bytes.length);
}

static void merge_tls_callbacks(PeLayout *layout, PeSection *directory) {
    uint32_t index;
    for (index = 0; index < layout->callbacks.length; index++) {
        const PeContribution *callback = &layout->callbacks.data[index];
        LinkObject *object = &layout->linker->objects.data[callback->object];
        const ObjSection *input = &object->object.sections.data[callback->section];
        object->section_output[callback->section] = layout->tls_directory_section;
        object->section_address[callback->section] = directory->bytes.length;
        buffer_put(&directory->bytes, input->data.data, input->data.length);
    }
    buffer_zero(&directory->bytes, pe_pointer_size(layout->linker));
}

static const char *build_tls_directory(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    PeSection *directory;
    uint32_t found;
    unsigned width = pe_pointer_size(linker), directory_size = pe_tls_directory_size(linker);
    const char *index_name = pe_tls_index_name(linker);
    if (layout->tls_directory_symbol) {
        const PeSymbol *symbol = layout->tls_directory_symbol;
        const LinkObject *object = &linker->objects.data[symbol->object_index];
        const ObjSymbol *input = &object->object.symbols.data[symbol->symbol_index];
        const ObjSection *section;
        if (input->section >= object->object.sections.length) return "invalid PE TLS directory section";
        section = &object->object.sections.data[input->section];
        if (input->offset > section->data.length || section->data.length - input->offset < directory_size)
            return "truncated input PE TLS directory";
        layout->tls_directory_section = object->section_output[input->section];
        layout->tls_directory_offset = object->section_address[input->section] + input->offset;
        return NULL;
    }
    if (layout->tls_section == PELINK_NO_SLOT) {
        PeSection *template;
        if (!layout->callbacks.length) return NULL;
        template = pe_out_section(layout, ".tls", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 1);
        layout->tls_section = (uint32_t)(template - layout->sections.data);
        buffer_zero(&template->bytes, 1);
    }
    found = map_get(&linker->symbol_names, index_name, strlen(index_name));
    if (found && linker->symbols.data[found - 1].defined) {
        const PeSymbol *symbol = &linker->symbols.data[found - 1];
        const Object *object = &linker->objects.data[symbol->object_index].object;
        const ObjSymbol *index = &object->symbols.data[symbol->symbol_index];
        const ObjSection *storage;
        uint64_t size;
        if (index->section >= object->sections.length) return "invalid PE TLS index section";
        storage = &object->sections.data[index->section];
        size = storage->flags & OBJ_SECTION_NOBITS ? storage->nobits_size : storage->data.length;
        if (!(storage->flags & OBJ_SECTION_WRITE) || (storage->flags & OBJ_SECTION_TLS) ||
            storage->align < 4 || index->offset % 4 || index->offset > size || size - index->offset < 4)
            return "the PE TLS index needs a writable, aligned DWORD outside the TLS template";
        layout->tls_index_symbol = symbol;
    } else {
        PeSection *index = pe_out_section(layout, ".data", IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE, 4);
        layout->tls_index_section = (uint32_t)(index - layout->sections.data);
        if (index->nobits) {
            layout->tls_index_offset = round_up(index->nobits_size, 4);
            index->nobits_size = layout->tls_index_offset + 4;
        } else {
            layout->tls_index_offset = round_up(index->bytes.length, 4);
            index->characteristics |= IMAGE_SCN_CNT_INITIALIZED_DATA;
            buffer_zero(&index->bytes, (size_t)layout->tls_index_offset - index->bytes.length + 4);
        }
    }

    directory = pe_out_section(layout, ".rdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, width);
    if (directory->nobits) return "the PE TLS directory needs initialized storage";
    layout->tls_directory_section = (uint32_t)(directory - layout->sections.data);
    layout->tls_directory_offset = round_up(directory->bytes.length, width);
    buffer_zero(&directory->bytes, (size_t)layout->tls_directory_offset - directory->bytes.length +
                                   directory_size);
    merge_tls_callbacks(layout, directory);
    return NULL;
}

/* Assigns each output section an RVA (SectionAlignment-rounded) and file
 * offset (FileAlignment-rounded), in the order they were first merged; then
 * converts every input section's local offset (recorded by merge_sections)
 * into that section's own final absolute RVA. headers_size is the final,
 * FileAlignment-rounded size of every header byte preceding the first
 * section (DOS header, PE signature, file header, optional header, section
 * headers). */
static uint64_t assign_addresses(PeLayout *layout, uint64_t headers_size) {
    uint64_t rva = round_up(headers_size, PE_SECTION_ALIGN);
    uint64_t file_offset = headers_size;
    uint32_t index, object_index;
    for (index = 0; index < layout->sections.length; index++) {
        PeSection *section = &layout->sections.data[index];
        section->rva = rva;
        if (section->nobits || !section->bytes.length) {
            section->file_offset = 0;
            section->raw_size = 0;
        } else {
            section->file_offset = file_offset;
            section->raw_size = round_up(section->bytes.length, PE_FILE_ALIGN);
            file_offset += section->raw_size;
        }
        rva += round_up(pe_virtual_size(section), PE_SECTION_ALIGN);
    }
    for (object_index = 0; object_index < layout->linker->objects.length; object_index++) {
        LinkObject *link_object = &layout->linker->objects.data[object_index];
        Object *object = &link_object->object;
        uint32_t section_index;
        for (section_index = 0; section_index < object->sections.length; section_index++) {
            if (link_object->section_output[section_index] == PELINK_NO_SLOT) continue;
            link_object->section_address[section_index] +=
                layout->sections.data[link_object->section_output[section_index]].rva;
        }
    }
    return file_offset;
}

/* Ordinary section and IAT addresses are RVAs. COFF absolute symbols have
 * a fixed value and use the same address independently of the image base. */
static bool resolve_symbol_address(PeLayout *layout, uint32_t object_index, uint32_t symbol_index,
                                   PeAddress *address) {
    const LinkObject *input = &layout->linker->objects.data[object_index];
    const ObjSymbol *obj_symbol = &input->object.symbols.data[symbol_index];
    address->absolute = false;
    address->section_rva = 0;
    if (obj_symbol->flags & OBJ_SYMBOL_GLOBAL) {
        const char *name = obj_symbol->name;
        uint32_t index = input->global_indices[symbol_index];
        /* A discarded COMDAT may refer to a definition kept in a different object. */
        const PeSymbol *symbol = index ? &layout->linker->symbols.data[index - 1]
                                       : pe_symbol_lookup(layout->linker, name);
        uint32_t remaining = layout->linker->symbols.length;
        while (!symbol || !symbol->defined) {
            bool indirect = !strncmp(name, "__imp_", 6);
            const char *bare_name = name + (indirect ? 6 : 0);
            uint32_t found = map_get(&layout->linker->import_names, bare_name, strlen(bare_name));
            if (found && (indirect || layout->linker->imports.data[found - 1].needs_thunk)) {
                const PeImport *import = &layout->linker->imports.data[found - 1];
                address->value = indirect ? import->iat_rva : import->thunk_rva;
                return true;
            }
            int list = startup_list(name);
            if (list >= 0 && layout->startup[list]) {
                address->value = address->section_rva = layout->sections.data[layout->startup[list] - 1].rva;
                return true;
            }
            if (layout->tls_index_section != PELINK_NO_SLOT && !strcmp(name, pe_tls_index_name(layout->linker))) {
                address->section_rva = layout->sections.data[layout->tls_index_section].rva;
                address->value = address->section_rva + layout->tls_index_offset;
                return true;
            }
            if (layout->linker->pe32 && !strcmp(name, "__tls_array")) {
                address->absolute = true;
                address->value = 0x2c; /* Offset of ThreadLocalStoragePointer in the x86 TEB. */
                return true;
            }
            if (layout->load_config_section != PELINK_NO_SLOT && !strcmp(name, "___safe_se_handler_count")) {
                address->absolute = true;
                address->value = layout->safe_handler_count;
                return true;
            }
            if (layout->load_config_section != PELINK_NO_SLOT && !strcmp(name, "___safe_se_handler_table")) {
                if (layout->safe_handler_count) {
                    address->section_rva = layout->sections.data[layout->safe_seh_section].rva;
                    address->value = address->section_rva + layout->safe_seh_offset;
                } else {
                    address->absolute = true;
                    address->value = 0;
                }
                return true;
            }
            if (!strcmp(name, layout->linker->pe32 ? "___ImageBase" : "__ImageBase") || !strcmp(name, "__AbsoluteZero")) {
                address->absolute = !strcmp(name, "__AbsoluteZero");
                address->value = 0;
                return true;
            }
            if (!symbol || !symbol->alternate) {
                report_unresolved(layout->linker, bare_name, indirect);
                return false;
            }
            if (!remaining--) { layout->linker->error = "cyclic PE alternate symbol names"; return false; }
            name = symbol->alternate;
            symbol = pe_symbol_lookup(layout->linker, name);
        }
        object_index = symbol->object_index;
        obj_symbol = &layout->linker->objects.data[object_index].object.symbols.data[symbol->symbol_index];
        if (obj_symbol->section == OBJ_COMMON) {
            address->section_rva = layout->sections.data[layout->common_section].rva;
            address->value = address->section_rva + symbol->common_offset;
            return true;
        }
    }
    if (obj_symbol->section == OBJ_ABS) {
        address->absolute = true;
        address->value = obj_symbol->offset;
        return true;
    }
    if (obj_symbol->section == OBJ_UNDEF) {
        layout->linker->error = "a local symbol used by a relocation is never defined";
        return false;
    }
    if (obj_symbol->section >= layout->linker->objects.data[object_index].object.sections.length) {
        layout->linker->error = "invalid PE symbol section";
        return false;
    }
    {
        const LinkObject *object = &layout->linker->objects.data[object_index];
        uint32_t section = obj_symbol->section;
        if (object->section_output[section] == PELINK_NO_SLOT) {
            /* GNU jump tables may reference the section symbol, not the
             * exported function. Keep the section-relative addend. */
            const ObjSection *source = &object->object.sections.data[section];
            const char *key = source->comdat ? source->comdat->key : NULL;
            const PeSymbol *kept = key ? pe_symbol_lookup(layout->linker, key) : NULL;
            if (kept && kept->defined && !strcmp(source->name, obj_symbol->name)) {
                object = &layout->linker->objects.data[kept->object_index];
                section = object->object.symbols.data[kept->symbol_index].section;
            }
        }
        uint32_t section_index = section < object->object.sections.length ? object->section_output[section] : PELINK_NO_SLOT;
        if (section_index == PELINK_NO_SLOT) {
            layout->linker->error = arena_printf(layout->linker->arena,
                "PE relocation refers to a local symbol in a discarded COMDAT: %s (%s)", obj_symbol->name, object->name);
            return false;
        }
        address->section_rva = layout->sections.data[section_index].rva;
        address->value = object->section_address[section] + obj_symbol->offset;
    }
    return true;
}

static bool resolve_all_global_addresses(PeLayout *layout) {
    uint32_t index;
    for (index = 0; index < layout->linker->symbols.length; index++) {
        PeSymbol *symbol = &layout->linker->symbols.data[index];
        PeAddress address;
        if (!symbol->defined) continue;
        if (!resolve_symbol_address(layout, symbol->object_index, symbol->symbol_index, &address)) return false;
        symbol->address = address.value;
    }
    return true;
}

static const char *patch_tls_directory(PeLayout *layout) {
    const PeSection *tls;
    PeSection *directory;
    uint64_t pointers[4], directory_rva;
    uint32_t index, alignment, alignment_code = 1;
    unsigned width = pe_pointer_size(layout->linker), directory_size = pe_tls_directory_size(layout->linker);
    size_t offset;
    if (layout->tls_directory_section == PELINK_NO_SLOT || layout->tls_section == PELINK_NO_SLOT) return NULL;
    tls = &layout->sections.data[layout->tls_section];
    directory = &layout->sections.data[layout->tls_directory_section];
    offset = (size_t)layout->tls_directory_offset;
    if (tls->align > 8192) return "PE TLS alignment exceeds the directory's alignment field";
    for (alignment = tls->align; alignment > 1; alignment >>= 1) alignment_code++;
    if (layout->tls_directory_symbol) {
        uint32_t mask = 15u << 20, alignment_bits = alignment_code << 20;
        uint32_t characteristics = read_u32((const uint8_t *)directory->bytes.data + offset + directory_size - 4);
        if (alignment_bits > (characteristics & mask))
            write_u32_at(&directory->bytes, offset + directory_size - 4, (characteristics & ~mask) | alignment_bits);
        return NULL;
    }
    directory_rva = directory->rva + offset;
    if (directory_rva + directory_size + width > UINT32_MAX)
        return "PE TLS directory exceeds the RVA range";
    pointers[0] = tls->rva;
    pointers[1] = tls->rva + tls->bytes.length;
    pointers[2] = layout->tls_index_symbol ? layout->tls_index_symbol->address :
                  layout->sections.data[layout->tls_index_section].rva + layout->tls_index_offset;
    pointers[3] = directory_rva + directory_size;
    for (index = 0; index < 4; index++) {
        write_pe_pointer(layout->linker, &directory->bytes, offset + index * width, layout->image_base + pointers[index]);
        if (layout->relocatable_image) {
            uint32_t rva = (uint32_t)directory_rva + index * width;
            VECTOR_PUSH(layout->linker->arena, layout->base_relocations, rva);
        }
    }
    write_u32_at(&directory->bytes, offset + directory_size - 4, alignment_code << 20);
    return NULL;
}

/* An input can already contain .idata contributions. Append the directory
 * and two equally sized tables, each with a null entry per DLL. */
static void reserve_imports(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    unsigned width = pe_pointer_size(linker);
    size_t dll_count = linker->dlls.length;
    if (!dll_count) return;

    PeSection *idata = pe_out_section(layout, ".idata", IMAGE_SCN_CNT_INITIALIZED_DATA |
                                      IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE, width);
    layout->idata_section = (uint32_t)(idata - layout->sections.data);
    materialize_zeros(idata);
    Buffer *bytes = &idata->bytes;
    buffer_align(bytes, width);
    layout->import_offset = bytes->length;
    layout->import_size = (dll_count + 1) * PE_IMPORT_DESCRIPTOR_SIZE;
    layout->iat_size = (linker->imports.length + dll_count) * width;
    buffer_zero(bytes, layout->import_size);
    buffer_align(bytes, width);
    layout->iat_offset = bytes->length + layout->iat_size;
    buffer_zero(bytes, 2 * layout->iat_size);

    for (uint32_t index = 0; index < linker->imports.length; index++) {
        PeImport *import = &linker->imports.data[index];
        const ImportRecord *record = &import->record;
        if (record->by_ordinal) continue;
        import->hint_name_offset = (uint32_t)bytes->length;
        buffer_u16(bytes, record->ordinal_or_hint);
        buffer_put(bytes, record->export_name, record->export_name_length);
        buffer_u8(bytes, 0);
        buffer_align(bytes, 2);
    }
    for (uint32_t index = 0; index < dll_count; index++) {
        PeDll *dll = &linker->dlls.data[index];
        dll->name_offset = strings_add(bytes, dll->name);
    }
}

static void write_imports(PeLayout *layout) {
    if (layout->idata_section == PELINK_NO_SLOT) return;
    PeLinker *linker = layout->linker;
    PeSection *idata = &layout->sections.data[layout->idata_section];
    Buffer *bytes = &idata->bytes;
    unsigned width = pe_pointer_size(linker);
    uint64_t ordinal_bit = UINT64_C(1) << (width * 8 - 1);
    size_t lookup = layout->iat_offset - layout->iat_size;

    for (uint32_t index = 0; index < linker->dlls.length; index++) {
        PeDll *dll = &linker->dlls.data[index];
        size_t descriptor = layout->import_offset + (size_t)index * PE_IMPORT_DESCRIPTOR_SIZE;
        write_u32_at(bytes, descriptor, (uint32_t)(idata->rva + lookup));
        write_u32_at(bytes, descriptor + 12, (uint32_t)(idata->rva + dll->name_offset));
        write_u32_at(bytes, descriptor + 16, (uint32_t)(idata->rva + lookup + layout->iat_size));
        dll->next_lookup = lookup;
        lookup += ((size_t)dll->import_count + 1) * width;
    }
    for (uint32_t index = 0; index < linker->imports.length; index++) {
        PeImport *import = &linker->imports.data[index];
        PeDll *dll = &linker->dlls.data[import->dll_index];
        uint64_t thunk = import->record.by_ordinal ? ordinal_bit | import->record.ordinal_or_hint
                                                  : idata->rva + import->hint_name_offset;
        write_pe_pointer(linker, bytes, dll->next_lookup, thunk);
        import->iat_rva = idata->rva + dll->next_lookup + layout->iat_size;
        dll->next_lookup += width;
    }
    /* The loader replaces the IAT copy with resolved addresses. */
    memcpy(bytes->data + layout->iat_offset, bytes->data + layout->iat_offset - layout->iat_size,
           layout->iat_size);
}

static void build_import_thunks(PeLayout *layout) {
    PeSection *text = NULL;
    uint32_t index;
    unsigned align = layout->linker->arm64 ? 4 : 1;
    for (index = 0; index < layout->linker->imports.length; index++) {
        PeImport *import = &layout->linker->imports.data[index];
        if (!import->needs_thunk) continue;
        if (!text) {
            text = pe_out_section(layout, ".text", IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE, align);
            layout->thunk_section = (uint32_t)(text - layout->sections.data);
            buffer_align(&text->bytes, align);
        }
        import->thunk_rva = text->bytes.length;
        if (layout->linker->arm64)
            buffer_zero(&text->bytes, 12);
        else
            buffer_put(&text->bytes, "\xff\x25\0\0\0\0", 6); /* JMP through an IAT slot. */
    }
}

static const char *patch_import_thunks(PeLayout *layout) {
    PeSection *text;
    uint32_t index;
    if (layout->thunk_section == PELINK_NO_SLOT) return NULL;
    text = &layout->sections.data[layout->thunk_section];
    for (index = 0; index < layout->linker->imports.length; index++) {
        PeImport *import = &layout->linker->imports.data[index];
        size_t offset;
        int64_t displacement;
        if (!import->needs_thunk) continue;
        offset = (size_t)import->thunk_rva;
        import->thunk_rva += text->rva;
        if (layout->linker->arm64) {
            const char *error = link_arm64_stub(text->bytes.data + offset, import->thunk_rva,
                                                import->iat_rva, false);
            if (error) return error;
            continue;
        }
        if (layout->linker->pe32) {
            uint64_t address = layout->image_base + import->iat_rva;
            uint64_t location = import->thunk_rva + 2;
            if (address > UINT32_MAX || location > UINT32_MAX) return "PE32 import thunk is out of range";
            write_u32_at(&text->bytes, offset + 2, (uint32_t)address);
            if (layout->relocatable_image) VECTOR_PUSH(layout->linker->arena, layout->base_relocations, (uint32_t)location);
            continue;
        }
        displacement = (int64_t)import->iat_rva - (int64_t)import->thunk_rva - 6;
        if (displacement < INT32_MIN || displacement > INT32_MAX) return "PE import thunk is out of range";
        write_u32_at(&text->bytes, offset + 2, (uint32_t)displacement);
    }
    return NULL;
}

static const char *apply_relocations(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    uint32_t object_index;
    for (object_index = 0; object_index < linker->objects.length; object_index++) {
        LinkObject *link_object = &linker->objects.data[object_index];
        Object *object = &link_object->object;
        uint32_t section_index;
        for (section_index = 0; section_index < object->sections.length; section_index++) {
            ObjSection *section = &object->sections.data[section_index];
            PeSection *out;
            uint64_t base_rva;
            uint32_t reloc_index;
            if (!section->relocs.length || (section->flags & OBJ_SECTION_DISCARDED)) continue;
            out = &layout->sections.data[link_object->section_output[section_index]];
            base_rva = link_object->section_address[section_index] - out->rva;
            for (reloc_index = 0; reloc_index < section->relocs.length; reloc_index++) {
                ObjReloc *reloc = &section->relocs.data[reloc_index];
                uint64_t p = link_object->section_address[section_index] + reloc->offset;
                size_t at = (size_t)(base_rva + reloc->offset);
                PeAddress address;
                uint64_t value;
                if (!resolve_symbol_address(layout, object_index, reloc->symbol, &address)) return linker->error;
                value = address.value + (address.absolute ? 0 : layout->image_base) + (uint64_t)reloc->addend;
                switch (reloc->kind) {
                case OBJ_REL_ABS32:
                case OBJ_REL_ABS64:
                    if (layout->relocatable_image && !address.absolute) {
                        if (p > UINT32_MAX) return "PE base relocation exceeds 32 bits";
                        VECTOR_PUSH(linker->arena, layout->base_relocations, (uint32_t)p);
                    }
                    if (reloc->kind == OBJ_REL_ABS32) {
                        if (value > UINT32_MAX && !fits_signed_field(value, 32))
                            return "PE32 absolute relocation exceeds 32 bits";
                        write_u32_at(&out->bytes, at, (uint32_t)value);
                    } else {
                        write_u64_at(&out->bytes, at, value);
                    }
                    break;
                case OBJ_REL_PC32:
                    value -= layout->image_base + p;
                    if (!fits_signed_field(value, 32))
                        return "PE PC-relative relocation exceeds 32 bits";
                    write_u32_at(&out->bytes, at, (uint32_t)value);
                    break;
                case OBJ_REL_ADDR32NB:
                    value -= layout->image_base;
                    if (value > UINT32_MAX) return "PE image-relative relocation exceeds 32 bits";
                    write_u32_at(&out->bytes, at, (uint32_t)value);
                    break;
                case OBJ_REL_SECREL32:
                    if (!address.section_rva) return "PE section-relative relocation has no target section";
                    value = address.value - address.section_rva + (uint64_t)reloc->addend;
                    if (value > UINT32_MAX) return "PE section-relative relocation exceeds 32 bits";
                    write_u32_at(&out->bytes, at, (uint32_t)value);
                    break;
                case OBJ_REL_ARM64_TLS_LE_HI12:
                case OBJ_REL_ARM64_TLS_LE_LO12_NC: {
                    const char *error;
                    if (!address.section_rva) return "PE TLS relocation has no target section";
                    uint64_t offset = address.value - address.section_rva + (uint64_t)reloc->addend;
                    error = link_arm64_relocate(&out->bytes, at, reloc, offset, p, false);
                    if (error) return error;
                    break;
                }
                default: {
                    const char *error;
                    if (!linker->arm64) return "an unsupported relocation kind reached the PE linker core";
                    error = link_arm64_relocate(&out->bytes, at, reloc, value, layout->image_base + p, false);
                    if (error) return error;
                    break;
                }
                }
            }
        }
    }
    return NULL;
}

static int compare_runtime_functions(const void *left, const void *right) {
    uint32_t first = read_u32(left), second = read_u32(right);
    return (first > second) - (first < second);
}

static const char *sort_runtime_functions(PeLayout *layout) {
    Buffer *table;
    size_t offset;
    unsigned record_size = pe_runtime_function_size(layout->linker);
    if (layout->pdata_section == PELINK_NO_SLOT) return NULL;
    table = &layout->sections.data[layout->pdata_section].bytes;
    if (!table->length) return NULL;
    size_t kept = 0;
    for (offset = 0; offset < table->length; offset += record_size) {
        const uint8_t *record = (const uint8_t *)table->data + offset;
        uint32_t start = read_u32(record), second = read_u32(record + 4);
        if (layout->linker->arm64) {
            if (!start || (start & 3) || !second || (second & 3) == 3)
                return "invalid ARM64 PE runtime function record";
        } else if (!start || start > second || !read_u32(record + 8)) {
            return "invalid PE runtime function record";
        } else if (start == second) {
            /* GCC may emit an empty cold fragment with no covered PC. */
            continue;
        }
        if (kept != offset) memmove(table->data + kept, record, record_size);
        kept += record_size;
    }
    /* Section addresses are fixed. Shrink only the directory, even when
     * the discarded records straddle a section alignment boundary. */
    layout->pdata_size = kept;
    memset(table->data + kept, 0, table->length - kept);
    qsort(table->data, kept / record_size, record_size, compare_runtime_functions);
    return NULL;
}

static int compare_exports(const void *left, const void *right) {
    const PeExport *first = left, *second = right;
    return strcmp(first->name, second->name);
}

static const char *build_edata(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    PeSection *section;
    Map names = {0};
    uint32_t object_index;
    uint64_t size = PE_EXPORT_DIRECTORY_SIZE + strlen(layout->library_name) + 1;

    for (object_index = 0; object_index < linker->objects.length; object_index++) {
        const Object *object = &linker->objects.data[object_index].object;
        uint32_t index;
        if (object->unsupported_exports) return "unsupported PE DLL export directive";
        for (index = 0; index < object->exports.length; index++) {
            const ObjAlias *request = &object->exports.data[index];
            MapSlot *slot = map_name(linker->arena, &names, request->name);
            PeExport item = {request->name, pe_symbol_lookup(linker, request->target)};
            if (!item.definition || !item.definition->defined) {
                report_unresolved(linker, request->target, false);
                return linker->error;
            }
            if (slot->value) {
                if (layout->exports.data[slot->value - 1].definition != item.definition)
                    return "conflicting definitions for a PE DLL export";
                continue;
            }
            if (layout->exports.length == UINT16_MAX) return "too many PE DLL exports";
            size += 10 + (uint64_t)slot->length + 1; /* Function RVA, name RVA, ordinal and the string. */
            if (size > UINT32_MAX) return "PE DLL export table is too large";
            VECTOR_PUSH(linker->arena, layout->exports, item);
            slot->value = layout->exports.length;
        }
    }
    if (!layout->exports.length) return NULL;
    qsort(layout->exports.data, layout->exports.length, sizeof *layout->exports.data, compare_exports);
    section = pe_out_section(layout, ".edata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 4);
    layout->edata_section = (uint32_t)(section - layout->sections.data);
    buffer_zero(&section->bytes, (size_t)size);
    return NULL;
}

static const char *patch_edata(PeLayout *layout) {
    PeSection *section;
    Buffer *bytes;
    uint32_t count = layout->exports.length, index;
    size_t functions = PE_EXPORT_DIRECTORY_SIZE, names = functions + (size_t)count * 4;
    size_t ordinals = names + (size_t)count * 4, strings = ordinals + (size_t)count * 2;
    size_t library_length = strlen(layout->library_name) + 1;
    if (layout->edata_section == PELINK_NO_SLOT) return NULL;
    section = &layout->sections.data[layout->edata_section];
    bytes = &section->bytes;
    if (section->rva + bytes->length > UINT32_MAX) return "PE DLL export table exceeds the RVA range";
    write_u32_at(bytes, 12, (uint32_t)(section->rva + strings));
    write_u32_at(bytes, 16, 1); /* Ordinal base. */
    write_u32_at(bytes, 20, count);
    write_u32_at(bytes, 24, count);
    write_u32_at(bytes, 28, (uint32_t)(section->rva + functions));
    write_u32_at(bytes, 32, (uint32_t)(section->rva + names));
    write_u32_at(bytes, 36, (uint32_t)(section->rva + ordinals));
    memcpy(bytes->data + strings, layout->library_name, library_length);
    strings += library_length;
    for (index = 0; index < count; index++) {
        const PeExport *item = &layout->exports.data[index];
        const PeSymbol *definition = item->definition;
        const Object *object = &layout->linker->objects.data[definition->object_index].object;
        const ObjSymbol *symbol = &object->symbols.data[definition->symbol_index];
        size_t length = strlen(item->name) + 1;
        if (symbol->section == OBJ_ABS || definition->address > UINT32_MAX)
            return "a PE DLL export must point inside the image";
        if (symbol->section < object->sections.length && (object->sections.data[symbol->section].flags & OBJ_SECTION_TLS))
            return "a PE DLL cannot export a thread-local variable";
        write_u32_at(bytes, functions + 4 * (size_t)index, (uint32_t)definition->address);
        write_u32_at(bytes, names + 4 * (size_t)index, (uint32_t)(section->rva + strings));
        write_u16_at(bytes, ordinals + 2 * (size_t)index, (uint16_t)index);
        memcpy(bytes->data + strings, item->name, length);
        strings += length;
    }
    return NULL;
}

static int compare_rvas(const void *left, const void *right) {
    uint32_t first = *(const uint32_t *)left, second = *(const uint32_t *)right;
    return (first > second) - (first < second);
}

static const char *reserve_win32_load_config(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    const PeSymbol *config = pe_symbol_lookup(linker, "__load_config_used");
    PeSection *data;
    uint64_t count = 0;
    uint32_t index;
    if (!linker->pe32) return NULL;
    for (index = 0; index < linker->objects.length; index++)
        count += linker->objects.data[index].object.safe_handlers.length;
    if (!count && (!config || !config->defined)) return NULL;
    if (count > UINT32_MAX / 4) return "too many PE32 SafeSEH handlers";
    if (count) {
        for (index = 0; index < linker->objects.length; index++) {
            const LinkObject *input = &linker->objects.data[index];
            uint32_t section;
            if (input->object.safe_seh) continue;
            for (section = 0; section < input->object.sections.length; section++) {
                const ObjSection *code = &input->object.sections.data[section];
                if ((code->flags & (OBJ_SECTION_EXEC | OBJ_SECTION_DISCARDED)) == OBJ_SECTION_EXEC &&
                    code->data.length)
                    return arena_printf(linker->arena, "PE32 SafeSEH metadata missing from %s", input->name);
            }
        }
        data = pe_out_section(layout, ".rdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 4);
        if (data->nobits) return "PE32 SafeSEH needs initialized read-only data";
        layout->safe_seh_section = (uint32_t)(data - layout->sections.data);
        layout->safe_seh_offset = round_up(data->bytes.length, 4);
        buffer_zero(&data->bytes, (size_t)layout->safe_seh_offset - data->bytes.length + (size_t)count * 4);
        layout->safe_handler_count = (uint32_t)count;
    }
    if (config && config->defined) {
        const LinkObject *object = &linker->objects.data[config->object_index];
        const ObjSymbol *symbol = &object->object.symbols.data[config->symbol_index];
        const ObjSection *input;
        if (symbol->section >= object->object.sections.length) return "invalid PE32 load configuration symbol";
        input = &object->object.sections.data[symbol->section];
        if (symbol->offset > input->data.length || input->data.length - symbol->offset < PE32_LOAD_CONFIG_SIZE)
            return "truncated PE32 load configuration";
        layout->load_config_size = read_u32((const uint8_t *)input->data.data + symbol->offset);
        if (layout->load_config_size < PE32_LOAD_CONFIG_SIZE || layout->load_config_size > input->data.length - symbol->offset)
            return "invalid PE32 load configuration size";
        layout->load_config_section = object->section_output[symbol->section];
        layout->load_config_offset = object->section_address[symbol->section] + symbol->offset;
        layout->supplied_load_config = true;
    } else {
        data = pe_out_section(layout, ".rdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 4);
        if (data->nobits) return "PE32 load configuration needs initialized read-only data";
        layout->load_config_section = (uint32_t)(data - layout->sections.data);
        layout->load_config_offset = round_up(data->bytes.length, 4);
        layout->load_config_size = PE32_LOAD_CONFIG_SIZE;
        buffer_zero(&data->bytes, (size_t)layout->load_config_offset - data->bytes.length + PE32_LOAD_CONFIG_SIZE);
        write_u32_at(&data->bytes, (size_t)layout->load_config_offset, PE32_LOAD_CONFIG_SIZE);
    }
    return NULL;
}

static bool pe_executable_rva(const PeLayout *layout, uint64_t rva) {
    uint32_t index;
    for (index = 0; index < layout->sections.length; index++) {
        const PeSection *section = &layout->sections.data[index];
        if ((section->characteristics & IMAGE_SCN_MEM_EXECUTE) && rva >= section->rva &&
            rva - section->rva < section->bytes.length) return true;
    }
    return false;
}

static uint64_t safe_seh_table_va(const PeLayout *layout) {
    return layout->safe_handler_count ? layout->image_base + layout->sections.data[layout->safe_seh_section].rva +
                                       layout->safe_seh_offset : 0;
}

static void write_load_config_pointer(PeLayout *layout, PeSection *config, unsigned field, uint64_t address) {
    size_t offset = (size_t)layout->load_config_offset + field;
    write_u32_at(&config->bytes, offset, (uint32_t)address);
    if (address && layout->library_name)
        VECTOR_PUSH(layout->linker->arena, layout->base_relocations, (uint32_t)(config->rva + offset));
}

static const char *finish_win32_safe_seh(PeLayout *layout) {
    PeLinker *linker = layout->linker;
    uint32_t object_index, index, matched = 0, unique = 0;
    uint32_t *rvas;
    if (layout->load_config_section == PELINK_NO_SLOT) return NULL;
    rvas = arena_alloc(linker->arena, (size_t)layout->safe_handler_count * sizeof *rvas);
    for (object_index = 0; object_index < linker->objects.length; object_index++) {
        const Object *object = &linker->objects.data[object_index].object;
        for (index = 0; index < object->safe_handlers.length; index++) {
            uint32_t handler = object->safe_handlers.data[index];
            const ObjSymbol *symbol = &object->symbols.data[handler];
            PeAddress address;
            if (symbol->section < object->sections.length &&
                (object->sections.data[symbol->section].flags & OBJ_SECTION_DISCARDED)) continue;
            if (!resolve_symbol_address(layout, object_index, handler, &address)) return linker->error;
            if (address.absolute || address.value > UINT32_MAX || !pe_executable_rva(layout, address.value))
                return "a PE32 SafeSEH handler must point to executable code";
            rvas[matched++] = (uint32_t)address.value;
        }
    }
    if (matched) {
        Buffer *table = &layout->sections.data[layout->safe_seh_section].bytes;
        qsort(rvas, matched, sizeof *rvas, compare_rvas);
        for (index = 0; index < matched; index++)
            if (!index || rvas[index - 1] != rvas[index])
                write_u32_at(table, (size_t)layout->safe_seh_offset + (size_t)unique++ * 4, rvas[index]);
    }
    layout->safe_handler_count = unique;
    if (!layout->supplied_load_config) {
        PeSection *config = &layout->sections.data[layout->load_config_section];
        const PeSymbol *cookie = pe_symbol_lookup(linker, "___security_cookie");
        if (cookie && cookie->defined)
            write_load_config_pointer(layout, config, PE32_SECURITY_COOKIE, layout->image_base + cookie->address);
        write_load_config_pointer(layout, config, PE32_SEH_TABLE, safe_seh_table_va(layout));
        write_u32_at(&config->bytes, (size_t)layout->load_config_offset + PE32_SEH_TABLE + 4, unique);
    }
    return NULL;
}

static const char *check_win32_load_config(const PeLayout *layout) {
    const uint8_t *config;
    if (!layout->supplied_load_config) return NULL;
    config = (const uint8_t *)layout->sections.data[layout->load_config_section].bytes.data + layout->load_config_offset;
    if (read_u32(config + PE32_SEH_TABLE) != safe_seh_table_va(layout) ||
        read_u32(config + PE32_SEH_TABLE + 4) != layout->safe_handler_count)
        return "the PE32 load configuration does not describe the SafeSEH table";
    return NULL;
}

static void build_base_relocations(PeLayout *layout, uint64_t file_offset) {
    PeSection *section = &layout->sections.data[layout->reloc_section];
    Buffer *bytes = &section->bytes;
    uint32_t index = 0, count = layout->base_relocations.length;
    uint32_t type = layout->linker->pe32 ? PE_BASE_HIGHLOW : PE_BASE_DIR64;
    uint32_t *rvas = layout->base_relocations.data;
    if (count) {
        qsort(rvas, count, sizeof *rvas, compare_rvas);
        while (index < count) {
            uint32_t page = rvas[index] & ~(PE_SECTION_ALIGN - 1u);
            size_t header = bytes->length;
            buffer_zero(bytes, 8);
            do {
                uint32_t address = rvas[index++];
                if (index == count || rvas[index] != address) {
                    size_t offset = bytes->length;
                    buffer_zero(bytes, 2);
                    write_u16_at(bytes, offset, (uint16_t)(type << 12 | (address - page)));
                }
            } while (index < count && (rvas[index] & ~(PE_SECTION_ALIGN - 1u)) == page);
            if (bytes->length % 4) buffer_zero(bytes, 2);
            write_u32_at(bytes, header, page);
            write_u32_at(bytes, header + 4, (uint32_t)(bytes->length - header));
        }
    } else {
        /* An all-PC-relative image can move without any address fixups. */
        buffer_zero(bytes, 12);
        write_u32_at(bytes, 4, 12);
    }
    section->file_offset = file_offset;
    section->raw_size = round_up(bytes->length, PE_FILE_ALIGN);
}

static uint16_t optional_header_size(const PeLinker *linker) {
    return (uint16_t)((linker->pe32 ? 96 : 112) + PE_DIRECTORY_COUNT * 8);
}

static const char *resolve_inputs(PeLayout *layout, const char *entry_symbol) {
    PeLinker *linker = layout->linker;
    if (linker->error) return linker->error;
    if (entry_symbol) require_symbol(linker, entry_symbol, true);
    pe_linker_resolve(linker);
    if (linker->error) return linker->error;
    const PeSymbol *tls = pe_symbol_lookup(linker, linker->pe32 ? "__tls_used" : "_tls_used");
    if (tls && tls->defined) layout->tls_directory_symbol = tls;
    if (!entry_symbol) return NULL;
    const PeSymbol *entry = pe_symbol_lookup(linker, entry_symbol);
    if (!entry || !entry->defined) return "no definition of the entry symbol";
    if (!link_is_code(&linker->objects, entry->object_index, entry->symbol_index))
        return "the PE entry symbol must point to executable code";
    if (linker->standalone) {
        const PeSymbol *main_symbol = pe_symbol_lookup(linker, linker->pe32 ? "_main" : "main");
        if (main_symbol && main_symbol->defined &&
            !link_is_code(&linker->objects, main_symbol->object_index, main_symbol->symbol_index))
            return "standalone main must point to executable code";
    }
    layout->entry = entry;
    return NULL;
}

static const char *place_sections(PeLayout *layout) {
    const char *error = merge_sections(layout);
    if (error) return error;
    allocate_common_symbols(layout);
    error = build_tls_directory(layout);
    if (!error) error = reserve_win32_load_config(layout);
    if (error) return error;
    reserve_imports(layout);
    build_import_thunks(layout);
    if (layout->library_name) {
        error = build_edata(layout);
        if (error) return error;
    }
    if (layout->relocatable_image) {
        /* Reserve the last section. Its size depends on the final addresses. */
        const PeSection *reloc = pe_out_section(layout, ".reloc",
            IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_DISCARDABLE, 4);
        layout->reloc_section = (uint32_t)(reloc - layout->sections.data);
    }
    if (layout->sections.length > UINT16_MAX) return "too many sections in the PE image";
    uint64_t headers = PE_OPTIONAL_OFFSET + optional_header_size(layout->linker) +
                       (uint64_t)layout->sections.length * PE_SECTION_HEADER_SIZE;
    layout->header_size = round_up(headers, PE_FILE_ALIGN);
    layout->file_size = assign_addresses(layout, layout->header_size);
    return NULL;
}

static const char *patch_sections(PeLayout *layout) {
    write_imports(layout);
    const char *error = patch_import_thunks(layout);
    if (!error && !resolve_all_global_addresses(layout)) error = layout->linker->error;
    if (!error) error = finish_win32_safe_seh(layout);
    if (!error) error = apply_relocations(layout);
    if (!error) error = check_win32_load_config(layout);
    if (!error) error = patch_tls_directory(layout);
    if (!error) error = sort_runtime_functions(layout);
    if (!error && layout->library_name) error = patch_edata(layout);
    if (!error && layout->relocatable_image) {
        build_base_relocations(layout, layout->file_size);
        layout->file_size += layout->sections.data[layout->reloc_section].raw_size;
    }
    return error;
}

/* A size of zero selects the whole section. Absent directories stay zero. */
static void directory(const PeLayout *layout, uint8_t *table, unsigned index,
                      uint32_t section_index, uint64_t offset, uint64_t size) {
    if (section_index == PELINK_NO_SLOT) return;
    const PeSection *section = &layout->sections.data[section_index];
    if (!size) size = section->bytes.length;
    if (!size) return;
    put_u32(table + index * 8, (uint32_t)(section->rva + offset));
    put_u32(table + index * 8 + 4, (uint32_t)size);
}

static void write_directories(const PeLayout *layout, uint8_t *table) {
    directory(layout, table, 0, layout->edata_section, 0, 0);
    directory(layout, table, 1, layout->idata_section, layout->import_offset, layout->import_size);
    if (layout->pdata_size) directory(layout, table, 3, layout->pdata_section, 0, layout->pdata_size);
    directory(layout, table, 5, layout->reloc_section, 0, 0);
    directory(layout, table, 9, layout->tls_directory_section, layout->tls_directory_offset,
              pe_tls_directory_size(layout->linker));
    directory(layout, table, 10, layout->load_config_section, layout->load_config_offset, layout->load_config_size);
    directory(layout, table, 12, layout->idata_section, layout->iat_offset, layout->iat_size);
}

static void write_file_header(const PeLayout *layout, uint8_t *image) {
    const PeLinker *linker = layout->linker;
    uint8_t *header = image + PE_DOS_SIZE + 4;
    uint16_t flags = linker->pe32 ? 0x0102 : 0x0022;
    if (layout->library_name) flags |= 0x2000; /* IMAGE_FILE_DLL */
    if (!layout->relocatable_image) flags |= 1; /* IMAGE_FILE_RELOCS_STRIPPED */
    memcpy(image, "MZ", 2);
    put_u32(image + 0x3c, PE_DOS_SIZE);
    memcpy(image + PE_DOS_SIZE, "PE\0\0", 4);
    put_u16(header, linker->pe32 ? IMAGE_FILE_MACHINE_I386 :
                    linker->arm64 ? IMAGE_FILE_MACHINE_ARM64 : IMAGE_FILE_MACHINE_AMD64);
    put_u16(header + 2, (uint16_t)layout->sections.length);
    put_u16(header + 16, optional_header_size(linker));
    put_u16(header + 18, flags);
}

static void write_section(const PeSection *section, uint8_t *header, uint8_t *image) {
    size_t length = strlen(section->name);
    memcpy(header, section->name, length > 8 ? 8 : length);
    put_u32(header + 8, (uint32_t)pe_virtual_size(section));
    put_u32(header + 12, (uint32_t)section->rva);
    put_u32(header + 16, (uint32_t)section->raw_size);
    put_u32(header + 20, (uint32_t)section->file_offset);
    put_u32(header + 36, section->characteristics);
    if (section->bytes.length)
        memcpy(image + section->file_offset, section->bytes.data, section->bytes.length);
}

static const char *write_pe_image(const PeLayout *layout, char **output, size_t *output_length) {
    const PeLinker *linker = layout->linker;
    uint64_t size_of_code = 0, size_of_initialized_data = 0, size_of_uninitialized_data = 0;
    uint64_t base_of_code = 0, base_of_data = 0;
    uint64_t size_of_image = round_up(layout->header_size, PE_SECTION_ALIGN);
    uint32_t index;
    for (index = 0; index < layout->sections.length; index++) {
        const PeSection *section = &layout->sections.data[index];
        uint64_t end = round_up(section->rva + pe_virtual_size(section), PE_SECTION_ALIGN);
        if (end > size_of_image) size_of_image = end;
        if (section->characteristics & IMAGE_SCN_CNT_CODE) {
            size_of_code += section->raw_size;
            if (!base_of_code) base_of_code = section->rva;
        } else if (!base_of_data) base_of_data = section->rva;
        if (section->characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA) size_of_initialized_data += section->raw_size;
        if (section->characteristics & IMAGE_SCN_CNT_UNINITIALIZED_DATA)
            size_of_uninitialized_data += pe_virtual_size(section);
    }
    if (layout->file_size > UINT32_MAX || size_of_image > UINT32_MAX ||
        (linker->pe32 && layout->image_base + size_of_image > UINT32_MAX))
        return "PE image exceeds the 32-bit file offset or RVA range";

    /* Include alignment padding even after the last section. */
    uint8_t *image = calloc((size_t)layout->file_size, 1);
    if (!image) abort();
    write_file_header(layout, image);
    uint8_t *opt = image + PE_OPTIONAL_OFFSET;
    uint8_t *sections = opt + optional_header_size(linker);
    uint8_t *directories = sections - PE_DIRECTORY_COUNT * 8;
    const uint32_t memory_sizes[] = {0x100000, 0x1000, 0x100000, 0x1000}; /* Stack and heap reserve/commit. */
    unsigned width = pe_pointer_size(linker), field;
    put_u16(opt + 0, linker->pe32 ? 0x10b : 0x20b);
    put_u32(opt + 4, (uint32_t)size_of_code);
    put_u32(opt + 8, (uint32_t)size_of_initialized_data);
    put_u32(opt + 12, (uint32_t)size_of_uninitialized_data);
    put_u32(opt + 16, layout->entry ? (uint32_t)layout->entry->address : 0);
    put_u32(opt + 20, (uint32_t)base_of_code);
    if (linker->pe32) {
        put_u32(opt + 24, (uint32_t)base_of_data);
        put_u32(opt + 28, (uint32_t)layout->image_base);
    } else {
        put_u64(opt + 24, layout->image_base);
    }
    put_u32(opt + 32, PE_SECTION_ALIGN);
    put_u32(opt + 36, PE_FILE_ALIGN);
    put_u16(opt + 40, 6); /* MajorOperatingSystemVersion */
    put_u16(opt + 48, 6); /* MajorSubsystemVersion */
    put_u32(opt + 56, (uint32_t)size_of_image);
    put_u32(opt + 60, (uint32_t)layout->header_size);
    const char *entry = layout->entry ? layout->entry->name : "";
    bool gui = !layout->library_name && (!strcmp(entry, "WinMainCRTStartup") || !strcmp(entry, "wWinMainCRTStartup"));
    put_u16(opt + 68, gui ? IMAGE_SUBSYSTEM_WINDOWS_GUI : IMAGE_SUBSYSTEM_WINDOWS_CUI);
    put_u16(opt + 70, IMAGE_DLLCHARACTERISTICS_NX_COMPAT |
                      (layout->relocatable_image ? IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE : 0));
    for (field = 0; field < sizeof memory_sizes / sizeof *memory_sizes; field++)
        put_u32(opt + 72 + field * width, memory_sizes[field]);
    put_u32(directories - 4, PE_DIRECTORY_COUNT); /* NumberOfRvaAndSizes */
    write_directories(layout, directories);
    for (index = 0; index < layout->sections.length; index++)
        write_section(&layout->sections.data[index], sections + index * PE_SECTION_HEADER_SIZE, image);
    *output = (char *)image;
    *output_length = (size_t)layout->file_size;
    return NULL;
}

static const char *pe_layout(PeLinker *linker, const char *entry_symbol, const char *library_name,
                             char **output, size_t *output_length) {
    PeLayout layout = {
        .linker = linker, .library_name = library_name, .relocatable_image = library_name || linker->arm64,
        .image_base = linker->pe32 ? (library_name ? 0x10000000u : 0x00400000u)
                                  : (library_name ? PE_DLL_BASE : PE_IMAGE_BASE),
        .idata_section = PELINK_NO_SLOT, .thunk_section = PELINK_NO_SLOT, .pdata_section = PELINK_NO_SLOT,
        .edata_section = PELINK_NO_SLOT, .reloc_section = PELINK_NO_SLOT, .tls_section = PELINK_NO_SLOT,
        .tls_index_section = PELINK_NO_SLOT, .tls_directory_section = PELINK_NO_SLOT,
        .safe_seh_section = PELINK_NO_SLOT, .load_config_section = PELINK_NO_SLOT
    };
    const char *error = resolve_inputs(&layout, entry_symbol);
    if (!error) error = place_sections(&layout);
    if (!error) error = patch_sections(&layout);
    if (!error) error = write_pe_image(&layout, output, output_length);
    for (uint32_t index = 0; index < layout.sections.length; index++)
        free(layout.sections.data[index].bytes.data);
    return error;
}

const char *pe_linker_layout(PeLinker *linker, const char *entry_symbol, char **output, size_t *output_length) {
    if (!entry_symbol || !*entry_symbol) return "a PE executable needs an entry symbol";
    return pe_layout(linker, entry_symbol, NULL, output, output_length);
}

const char *pe_linker_layout_shared(PeLinker *linker, const char *library_name, const char *entry_symbol,
                                   char **output, size_t *output_length) {
    if (!library_name || !*library_name) return "a PE DLL needs a file name";
    if (entry_symbol && !*entry_symbol) return "a PE DLL entry symbol cannot be empty";
    return pe_layout(linker, entry_symbol, library_name, output, output_length);
}
