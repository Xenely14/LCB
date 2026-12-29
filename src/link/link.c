/* Input objects and symbol resolution for ELF and Mach-O. */
#include <string.h>

#include "object/bytes.h"
#include "link.h"

void linker_init(Linker *linker, Arena *arena, IrTarget target) {
    memset(linker, 0, sizeof *linker);
    linker->arena = arena;
    linker->target = target;
    linker->macho_arm64 = target == IR_TARGET_AARCH64_MACOS;
}

static void add_input(LinkObjects *objects, LinkObject input) {
    Arena *arena = input.object.arena;
    size_t sections = input.object.sections.length;
    input.section_output = arena_alloc(arena, sections * sizeof *input.section_output);
    input.section_address = arena_alloc(arena, sections * sizeof *input.section_address);
    input.global_indices = arena_alloc(arena, (size_t)input.object.symbols.length * sizeof *input.global_indices);
    VECTOR_PUSH(arena, *objects, input);
}

const char *link_read_object(LinkObjects *objects, Arena *arena, IrTarget target,
                             const char *name, const char *data, size_t length) {
    LinkObject input = {.name = name};
    object_init(&input.object, arena);
    const char *error = object_read(&input.object, target, data, length, OBJECT_FULL);
    if (error) object_free(&input.object);
    else add_input(objects, input);
    return error;
}

void link_free_objects(LinkObjects *objects) {
    for (uint32_t index = 0; index < objects->length; index++)
        object_free(&objects->data[index].object);
}

void linker_free(Linker *linker) {
    link_free_objects(&linker->objects);
}

GlobalSymbol *linker_lookup(Linker *linker, const char *name) {
    uint32_t found = map_get(&linker->global_names, name, strlen(name));
    return found ? &linker->globals.data[found - 1] : NULL;
}

GlobalSymbol *linker_global(Linker *linker, const char *name) {
    MapSlot *slot = map_name(linker->arena, &linker->global_names, name);
    if (!slot->value) {
        GlobalSymbol symbol = {.name = name, .kind = GSYM_UNDEFINED, .dyn_plt_stub = LINK_NO_SLOT};
        memset(symbol.slots, 0xff, sizeof symbol.slots);
        VECTOR_PUSH(linker->arena, linker->globals, symbol);
        slot->value = linker->globals.length;
    }
    return &linker->globals.data[slot->value - 1];
}

/* Save the index before resolving precedence. Definitions may change and
 * the global vector may move, but its indices stay valid across all inputs. */
static void merge_symbol(Linker *linker, uint32_t object_index, uint32_t symbol_index) {
    LinkObject *input = &linker->objects.data[object_index];
    const ObjSymbol *symbol = &input->object.symbols.data[symbol_index];
    bool weak = (symbol->flags & OBJ_SYMBOL_WEAK) != 0;
    if (!(symbol->flags & OBJ_SYMBOL_GLOBAL)) return;
    bool macho = ir_target_is_macos(linker->target);

    GlobalSymbol *global = linker_global(linker, symbol->name);
    /* ELF visibility comes from every declaration, even if a different
     * definition wins. Hidden takes precedence over protected. */
    if (!macho) {
        global->hidden |= (symbol->flags & OBJ_SYMBOL_HIDDEN) != 0;
        global->protected_definition |= (symbol->flags & OBJ_SYMBOL_PROTECTED) != 0;
    }
    input->global_indices[symbol_index] = (uint32_t)(global - linker->globals.data) + 1;
    if (symbol->section == OBJ_UNDEF || link_section_discarded(&input->object, symbol->section)) {
        if (!weak) global->strong_reference = true;
        if (global->kind == GSYM_UNDEFINED) {
            global->weak = !global->strong_reference;
            if (!global->weak || macho) ar_request(&linker->archives, symbol->name);
        }
        return;
    }
    /* ELF prefers common storage to a weak definition. Mach-O prefers
     * the definition. Both keep the first of several weak definitions. */
    if (symbol->section == OBJ_COMMON) {
        if (global->kind == GSYM_DEFINED && (macho || !global->weak)) return;
        global->kind = GSYM_COMMON;
        global->function = global->ifunc = false;
        global->weak = false;
        if (symbol->size > global->storage_size) global->storage_size = symbol->size;
        if (symbol->offset > global->storage_align) global->storage_align = symbol->offset;
        if (!global->storage_align) global->storage_align = 1;
        return;
    }
    if (weak && (global->kind == GSYM_DEFINED || (!macho && global->kind == GSYM_COMMON))) return;
    if (global->kind == GSYM_DEFINED && !global->weak) {
        linker->error = arena_printf(linker->arena, "multiple definitions of `%s' in %s and %s", symbol->name,
                                     linker->objects.data[global->object_index].name, input->name);
        return;
    }
    global->kind = GSYM_DEFINED;
    global->function = (symbol->flags & OBJ_SYMBOL_FUNCTION) != 0;
    global->ifunc = (symbol->flags & OBJ_SYMBOL_IFUNC) != 0;
    global->weak = weak;
    global->object_index = object_index;
    global->symbol_index = symbol_index;
}

uint32_t *linker_local_slot(LinkObject *object, uint32_t symbol, LinkSlot kind) {
    if (!object->local_slots[kind]) {
        size_t bytes = (size_t)object->object.symbols.length * sizeof(uint32_t);
        object->local_slots[kind] = arena_alloc(object->object.arena, bytes);
        memset(object->local_slots[kind], 0xff, bytes);
    }
    return &object->local_slots[kind][symbol];
}

static void select_elf_groups(Linker *linker, uint32_t object_index) {
    Object *object = &linker->objects.data[object_index].object;
    uint32_t index;
    for (index = 0; index < object->sections.length; index++) {
        ObjSection *section = &object->sections.data[index];
        if (!section->comdat) continue;
        MapSlot *group = map_name(linker->arena, &linker->comdat_groups, section->comdat->key);
        if (!group->value) group->value = object_index + 1;
        else if (group->value != object_index + 1) section->flags |= OBJ_SECTION_DISCARDED;
    }
}

static void register_object(Linker *linker) {
    uint32_t object_index = linker->objects.length - 1;
    uint32_t symbol_count = linker->objects.data[object_index].object.symbols.length;
    if (!ir_target_is_macos(linker->target)) select_elf_groups(linker, object_index);
    for (uint32_t index = 0; index < symbol_count && !linker->error; index++)
        merge_symbol(linker, object_index, index);
}

/* Minimal ELF process entry for int main(void). The kernel supplies a stack
 * but no return address. Exit with main's result using the target ABI. */
void linker_add_start(Linker *linker, const char *entry_symbol) {
    LinkObject start = {0};
    Object *object = &start.object;
    ObjSection *text;
    uint32_t entry, main_symbol;
    IrTarget target = linker->target;

    linker->standalone = true;
    start.name = "<standalone>";
    object_init(object, linker->arena);
    text = object_section(object, ".text", OBJ_SECTION_EXEC);
    text->align = 16;
    entry = object_symbol(object, entry_symbol);
    object_define(object, entry, 0, 0, OBJ_SYMBOL_GLOBAL | OBJ_SYMBOL_FUNCTION);
    main_symbol = object_symbol(object, "main");
    object->symbols.data[main_symbol].flags = OBJ_SYMBOL_GLOBAL | OBJ_SYMBOL_FUNCTION;
    if (target == IR_TARGET_AARCH64_LINUX) {
        object_reloc(text, object->arena, main_symbol, OBJ_REL_ARM64_CALL26, 0);
        buffer_u32(&text->data, 0x94000000); /* bl main */
        buffer_u32(&text->data, 0xd2800ba8); /* mov x8, #93 */
        buffer_u32(&text->data, 0xd4000001); /* svc #0 */
    } else if (target == IR_TARGET_RISCV64_LINUX) {
        object_reloc(text, object->arena, main_symbol, OBJ_REL_RISCV_CALL, 0);
        buffer_u32(&text->data, 0x00000097); /* auipc ra, %hi(main) */
        buffer_u32(&text->data, 0x000080e7); /* jalr ra, %lo(main)(ra) */
        buffer_u32(&text->data, 0x05d00893); /* li a7, 93 */
        buffer_u32(&text->data, 0x00000073); /* ecall */
    } else {
        bool i386 = target == IR_TARGET_X86_32_LINUX;
        if (!i386) buffer_u8(&text->data, 0x48); /* REX.W */
        buffer_put(&text->data, "\x83\xe4\xf0\xe8", 4); /* align stack, call main */
        object_reloc(text, object->arena, main_symbol, OBJ_REL_PC32, -4);
        buffer_u32(&text->data, 0);
        buffer_put(&text->data, i386 ? "\x89\xc3" : "\x89\xc7", 2); /* status in ebx or edi */
        buffer_u8(&text->data, 0xb8); /* mov eax, SYS_exit */
        buffer_u32(&text->data, target == IR_TARGET_X86_64_LINUX ? 60 : 1);
        uint32_t exit_offset = (uint32_t)text->data.length;
        buffer_put(&text->data, i386 ? "\xcd\x80" : "\x0f\x05", 2);
        if (target == IR_TARGET_X86_64_OPENBSD) {
            /* The loader needs the exact instruction address and syscall number. */
            ObjSection *pins = object_section(object, ".openbsd.syscalls", 0);
            pins->align = 4;
            object_reloc(pins, object->arena, entry, OBJ_REL_ABS32, exit_offset);
            buffer_u32(&pins->data, 0);
            buffer_u32(&pins->data, 1);
        }
    }
    add_input(&linker->objects, start);
    register_object(linker);
}

void linker_add_object(Linker *linker, const char *name, const char *data, size_t length) {
    if (linker->error) return;
    linker->error = link_read_object(&linker->objects, linker->arena, linker->target, name, data, length);
    if (!linker->error) register_object(linker);
}

void linker_add_archive(Linker *linker, const char *name, const char *data, size_t length) {
    if (!linker->error) linker->error = ar_add(&linker->archives, linker->arena, name, data, length);
}

void linker_add_shared(Linker *linker, const char *name, const char *data, size_t length, bool as_needed) {
    SharedLibrary library;
    if (linker->error) return;
    if (ir_target_is_macos(linker->target))
        linker->error = macho_is_dylib(data, length)
                        ? macho_dylib_read(&library, linker->arena, data, length, linker->macho_arm64)
                        : macho_tbd_read(&library, linker->arena, data, length, linker->macho_arm64);
    else
        linker->error = shared_library_read(&library, linker->arena, data, length, name);
    if (linker->error) return;

    /* Keep the first provider of a loader name. An unconditional request
     * overrides AS_NEEDED, even when it comes from a different script. */
    for (uint32_t index = 0; index < linker->shared_libraries.length; index++) {
        SharedLibrary *prior = &linker->shared_libraries.data[index];
        if (prior->elf_machine == library.elf_machine && !strcmp(prior->soname, library.soname)) {
            prior->as_needed &= as_needed;
            return;
        }
    }
    library.as_needed = as_needed;
    VECTOR_PUSH(linker->arena, linker->shared_libraries, library);
}

static GlobalSymbol *unresolved_global(Linker *linker, const char *name) {
    GlobalSymbol *global = linker_lookup(linker, name);
    return global && global->kind == GSYM_UNDEFINED ? global : NULL;
}

static GlobalSymbol *pending_import(Linker *linker, const char *name) {
    GlobalSymbol *global = unresolved_global(linker, name);
    return global && !global->hidden && !global->protected_definition ? global : NULL;
}

static bool needed_library(Linker *linker, const SharedLibrary *library) {
    uint32_t index;
    if (!library->as_needed) return true;
    for (index = 0; index < library->symbols.length; index++) {
        GlobalSymbol *global = pending_import(linker, library->symbols.data[index].name);
        if (global && global->strong_reference) return true;
    }
    return false;
}

/* Search libraries in command-line order, after all archive definitions. */
static void resolve_dynamic_symbols(Linker *linker) {
    uint32_t library_index, kept = 0;
    for (library_index = 0; library_index < linker->shared_libraries.length; library_index++) {
        SharedLibrary *library = &linker->shared_libraries.data[library_index];
        uint32_t symbol_index;
        if (!needed_library(linker, library)) continue;
        /* Copy aliases may require another resolution pass with these same indices. */
        library->as_needed = false;
        linker->shared_libraries.data[kept] = *library;
        for (symbol_index = 0; symbol_index < library->symbols.length; symbol_index++) {
            const SharedSymbol *symbol = &library->symbols.data[symbol_index];
            GlobalSymbol *global = pending_import(linker, symbol->name);
            if (!global) continue;
            global->kind = GSYM_DYNAMIC;
            global->function = symbol->function;
            global->weak = symbol->weak;
            global->is_tls = symbol->tls;
            global->shared_library_index = kept;
            global->shared_symbol_index = symbol_index;
            global->storage_size = symbol->copy_size;
            global->storage_align = symbol->copy_align;
        }
        kept++;
    }
    linker->shared_libraries.length = kept;
}

/* A required undefined symbol can pull in an archive member that defines it.
 * ELF weak references alone leave the member in the archive. */
static bool definition_needed(void *context, const char *name, const char *comdat) {
    Linker *linker = context;
    GlobalSymbol *global = unresolved_global(linker, name);
    if (!global || (!global->strong_reference && !ir_target_is_macos(linker->target))) return false;
    return !comdat || !map_get(&linker->comdat_groups, comdat, strlen(comdat));
}

static bool pull_relocatable(void *context, const char *archive, const ArchiveMember *member) {
    Linker *linker = context;
    linker_add_object(linker, ar_member_name(linker->arena, archive, member), member->data, member->length);
    return !linker->error;
}

void linker_resolve(Linker *linker) {
    ArchiveResolver resolver = {linker, definition_needed, pull_relocatable, NULL};
    if (!linker->error) ar_pull(&linker->archives, linker->target, &resolver);
}

/* Assembly entry points need not carry function type metadata. Check
 * the section and the offset instead, including for archive members. */
bool link_is_code(const LinkObjects *objects, uint32_t object_index, uint32_t symbol_index) {
    const Object *object = &objects->data[object_index].object;
    const ObjSymbol *symbol = &object->symbols.data[symbol_index];
    if (symbol->section >= object->sections.length) return false;
    const ObjSection *section = &object->sections.data[symbol->section];
    return (section->flags & OBJ_SECTION_EXEC) && symbol->offset < section->data.length;
}

static bool points_to_code(const Linker *linker, const GlobalSymbol *symbol) {
    if (symbol->kind == GSYM_DYNAMIC) return symbol->function;
    return symbol->kind == GSYM_DEFINED &&
           link_is_code(&linker->objects, symbol->object_index, symbol->symbol_index);
}

const char *linker_resolve_image(Linker *linker, const char *entry_symbol) {
    if (linker->error) return linker->error;
    if (entry_symbol) linker_global(linker, entry_symbol)->strong_reference = true;
    linker_resolve(linker);
    if (linker->error) return linker->error;
    /* Archive definitions take precedence over shared libraries. */
    resolve_dynamic_symbols(linker);
    if (entry_symbol) {
        const GlobalSymbol *entry = linker_lookup(linker, entry_symbol);
        if (!entry || entry->kind != GSYM_DEFINED) return "no definition of the entry symbol";
        if (!points_to_code(linker, entry)) return "the entry symbol must point to executable code";
    }
    if (linker->standalone) {
        const GlobalSymbol *main_symbol = linker_lookup(linker, "main");
        if (main_symbol && main_symbol->kind != GSYM_UNDEFINED && !points_to_code(linker, main_symbol))
            return "standalone main must point to executable code";
    }
    return NULL;
}

static void copy_key(char key[12], uint32_t library, uint64_t address) {
    put_u32((uint8_t *)key, library);
    put_u64((uint8_t *)key + 4, address);
}

static void copy_symbol_key(char key[12], const Linker *linker, const GlobalSymbol *symbol) {
    const SharedLibrary *library = &linker->shared_libraries.data[symbol->shared_library_index];
    copy_key(key, symbol->shared_library_index, library->symbols.data[symbol->shared_symbol_index].copy_address);
}

/* Definitions at the same DSO address must stay aliases after a copy. Export
 * the other names even when only one was mentioned by the executable. */
void linker_select_copy_aliases(Linker *linker) {
    Map groups = {0};
    uint32_t index, library_index;
    char key[12];
    for (index = 0; index < linker->globals.length; index++) {
        const GlobalSymbol *symbol = &linker->globals.data[index];
        if (symbol->kind != GSYM_COPY) continue;
        copy_symbol_key(key, linker, symbol);
        MapSlot *group = map_intern(linker->arena, &groups, key, sizeof key);
        if (!group->value) group->value = index + 1;
    }
    if (!groups.count) return;
    for (library_index = 0; library_index < linker->shared_libraries.length; library_index++) {
        const SharedLibrary *library = &linker->shared_libraries.data[library_index];
        for (index = 0; index < library->symbols.length; index++) {
            const SharedSymbol *symbol = &library->symbols.data[index];
            if (!symbol->copy_size) continue;
            copy_key(key, library_index, symbol->copy_address);
            if (map_get(&groups, key, sizeof key)) linker_global(linker, symbol->name);
        }
    }
    resolve_dynamic_symbols(linker);
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *symbol = &linker->globals.data[index], *leader;
        uint32_t found;
        if ((symbol->kind != GSYM_DYNAMIC && symbol->kind != GSYM_COPY) || !symbol->storage_size) continue;
        copy_symbol_key(key, linker, symbol);
        found = map_get(&groups, key, sizeof key);
        if (!found) continue;
        symbol->kind = GSYM_COPY;
        leader = &linker->globals.data[found - 1];
        if (leader->storage_size < symbol->storage_size) {
            if (leader->storage_align > symbol->storage_align) symbol->storage_align = leader->storage_align;
            map_intern(linker->arena, &groups, key, sizeof key)->value = index + 1;
        } else if (symbol->storage_align > leader->storage_align) {
            leader->storage_align = symbol->storage_align;
        }
    }
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *symbol = &linker->globals.data[index];
        if (symbol->kind != GSYM_COPY) continue;
        copy_symbol_key(key, linker, symbol);
        symbol->copy_leader = map_get(&groups, key, sizeof key) - 1;
    }
}
