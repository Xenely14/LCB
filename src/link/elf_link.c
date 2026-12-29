/* ELF image layout, relocation and serialization. */
#include <stdlib.h>
#include <string.h>

#include "object/bytes.h"
#include "object/elf_format.h"
#include "link.h"
#include "riscv64_link.h"

typedef struct {
    const char *name;
    uint32_t flags; /* OBJ_SECTION_*, OR'd from every contributor */
    uint32_t align;
    bool nobits;
    Buffer bytes;         /* meaningful unless nobits */
    uint64_t nobits_size; /* meaningful only if nobits */
    uint64_t vaddr;        /* assigned once section order is decided */
} OutSection;

/* These GOT entries have no per-symbol lookup slot. */
enum { GOT_TLS_MODULE = LINK_SLOT_COUNT, GOT_RESERVED, GOT_IFUNC_RESOLVER };

typedef struct {
    uint32_t object_index, symbol_index;
    uint8_t got_kind;
} Reference;

static GlobalSymbol *reference_global(const Linker *linker, const Reference *target) {
    return linker_symbol(linker, &linker->objects.data[target->object_index], target->symbol_index);
}

typedef Reference GotSlot;
typedef struct {
    Reference target;
    uint32_t resolver_slot;
    bool canonical;
} IpltStub;
typedef Reference PltStub; /* a dynamic (real shared-library) function's own jump-through-GOT stub */

typedef struct {
    uint64_t location, addend;
    uint32_t symbol, type;
    bool ifunc;
} DynamicRelocation;

typedef struct {
    uint32_t global_index, name_offset;
} DynamicSymbol;

typedef struct {
    uint16_t absolute, copy, global_data, jump_slot, relative;
    uint16_t tls_module, tls_offset, tls_thread_offset, tls_descriptor, irelative;
} RuntimeRelocations;

static const RuntimeRelocations *runtime_relocations(ElfMachine machine) {
    static const RuntimeRelocations i386 = {
        .absolute = 1, .copy = 5, .global_data = 6, .jump_slot = 7, .relative = 8,
        .tls_module = 35, .tls_offset = 36, .tls_thread_offset = 14, .tls_descriptor = 41, .irelative = 42
    };
    static const RuntimeRelocations x86_64 = {
        .absolute = 1, .copy = 5, .global_data = 6, .jump_slot = 7, .relative = 8,
        .tls_module = 16, .tls_offset = 17, .tls_thread_offset = 18, .tls_descriptor = 36, .irelative = 37
    };
    static const RuntimeRelocations arm64 = {
        .absolute = 257, .copy = 1024, .global_data = 1025, .jump_slot = 1026, .relative = 1027,
        .tls_module = 1028, .tls_offset = 1029, .tls_thread_offset = 1030, .tls_descriptor = 1031, .irelative = 1032
    };
    static const RuntimeRelocations riscv64 = {
        .absolute = 2, .copy = 4, .global_data = 2, .jump_slot = 5, .relative = 3,
        .tls_module = 7, .tls_offset = 9, .tls_thread_offset = 11, .tls_descriptor = 12, .irelative = 58
    };
    if (machine == ELF_MACHINE_RISCV) return &riscv64;
    return machine == ELF_MACHINE_ARM64 ? &arm64 : machine == ELF_MACHINE_386 ? &i386 : &x86_64;
}

typedef struct {
    uint32_t section, type, flags;
} BsdSegment;

typedef struct {
    Linker *linker;
    const RuntimeRelocations *runtime;
    VECTOR(OutSection) sections;
    Map input_sections[2]; /* separate file-backed and zero-filled contributions */
    VECTOR(GotSlot) got;
    VECTOR(IpltStub) iplt;
    VECTOR(Reference) ifunc_pointers;
    uint32_t got_section, iplt_section, iplt_reloc_section;
    size_t iplt_relocations, absolute_relocations;
    ElfMachine machine;
    ElfOsAbi osabi;
    uint32_t elf_flags;
    bool elf32, needs_got_base, executable_stack;

    uint64_t tdata_size, tbss_size, tls_align;
    Buffer tdata_bytes;
    uint32_t tls_section; /* index into `sections`, valid only if has_tls */
    uint32_t tls_module_slot; /* Local Dynamic GOT pair for this image */
    uint32_t tls_desc_section; /* resolver used by static TLS descriptors */
    uint32_t common_section; /* index into `sections`, or LINK_NO_SLOT if no COMMON symbol needed one */
    bool has_tls;

    bool shared, dynamic_linked, runtime_static_tls, has_ifunc;
    uint32_t dynsym_section, dynstr_section, hash_section, dynamic_section, dyn_reloc_section;
    uint32_t interp_section, plt_section, plt_reloc_section;
    BsdSegment bsd_segments[4];
    unsigned bsd_segment_count;
    VECTOR(DynamicSymbol) dynamic_symbols;
    VECTOR(DynamicRelocation) dynamic_relocations;
    VECTOR(uint32_t) needed_name_offsets;
    VECTOR(PltStub) plt;

    /* Segment geometry, filled in by assign_addresses. */
    uint64_t header_size; /* Main ELF header and program headers at LOAD_BASE. */
    uint64_t text_vaddr, text_size;
    uint64_t data_vaddr, data_filesz, data_memsz; /* data_memsz extends past data_filesz: the .bss tail */
} Layout;

#define LOAD_BASE 0x400000ull

static uint64_t segment_alignment(const Layout *layout) {
    return layout->machine == ELF_MACHINE_ARM64 ? 0x10000 : 0x1000;
}

static uint64_t vaddr_of(const Layout *layout, uint64_t address) {
    return layout->shared ? address - LOAD_BASE : address;
}

static unsigned word_size(const Layout *layout) { return layout->elf32 ? 4 : 8; }

static bool uses_bsd_startup(const Layout *layout) {
    return layout->osabi == ELF_OSABI_NETBSD || layout->osabi == ELF_OSABI_OPENBSD;
}

static bool program_header_mapping(const Layout *layout) {
    return layout->interp_section != LINK_NO_SLOT && uses_bsd_startup(layout);
}

static unsigned program_header_count(const Layout *layout, bool data) {
    /* Executable PT_LOAD and PT_GNU_STACK, then optional segments. */
    return 2 + data + layout->has_tls + (layout->shared || layout->dynamic_linked) +
           (layout->interp_section != LINK_NO_SLOT) + layout->bsd_segment_count +
           program_header_mapping(layout);
}

static uint64_t tls_block_size(const Layout *layout) {
    return round_up(layout->tdata_size + layout->tbss_size, layout->tls_align);
}

static uint64_t arm64_tprel(const Layout *layout, int64_t tls_offset) {
    /* AArch64 places the static TLS block after a two-word thread header. */
    return (uint64_t)tls_offset + tls_block_size(layout) + round_up(16, layout->tls_align);
}

static void write_word(const Layout *layout, Buffer *buffer, size_t offset, uint64_t value) {
    if (layout->elf32) write_u32_at(buffer, offset, (uint32_t)value);
    else write_u64_at(buffer, offset, value);
}

/* Linker tables are distinct even if an input chose the same section name. */
static OutSection *new_section(Layout *layout, const char *name, uint32_t flags, uint32_t align) {
    OutSection section = {.name = name, .flags = flags, .align = align ? align : 1};
    VECTOR_PUSH(layout->linker->arena, layout->sections, section);
    return &layout->sections.data[layout->sections.length - 1];
}

static OutSection *find_section(Layout *layout, const char *name) {
    uint32_t index;
    for (index = 0; index < layout->sections.length; index++)
        if (!strcmp(layout->sections.data[index].name, name)) return &layout->sections.data[index];
    return NULL;
}

static void add_bsd_segment(Layout *layout, const OutSection *section, uint32_t type, uint32_t flags) {
    if (section && (section->nobits ? section->nobits_size : section->bytes.length)) {
        BsdSegment segment = {(uint32_t)(section - layout->sections.data), type, flags};
        layout->bsd_segments[layout->bsd_segment_count++] = segment;
    }
}

static void add_openbsd_mutable(Layout *layout) {
    OutSection *section = find_section(layout, ".openbsd.mutable");
    uint32_t page = (uint32_t)segment_alignment(layout);
    if (!section) return;
    if (!(section->flags & OBJ_SECTION_WRITE) || (section->flags & OBJ_SECTION_EXEC)) {
        layout->linker->error = ".openbsd.mutable requires writable data";
        return;
    }

    /* The kernel changes permissions on whole pages. Isolate explicitly
     * mutable data from all other sections before assigning addresses. */
    if (section->align < page) section->align = page;
    if (section->nobits) section->nobits_size = round_up(section->nobits_size, page);
    else buffer_align(&section->bytes, page);
    add_bsd_segment(layout, section, PT_OPENBSD_MUTABLE, 6);
}

static void add_bsd_segments(Layout *layout) {
    bool netbsd = layout->osabi == ELF_OSABI_NETBSD;
    const char *note_name = netbsd ? ".note.netbsd.ident" : ".note.openbsd.ident";
    OutSection *note = find_section(layout, note_name);
    if (!note && !layout->shared) {
        const char *owner = netbsd ? "NetBSD" : "OpenBSD";
        note = new_section(layout, note_name, 0, 4);
        buffer_zero(&note->bytes, 24);
        write_u32_at(&note->bytes, 0, (uint32_t)strlen(owner) + 1);
        write_u32_at(&note->bytes, 4, 4);
        write_u32_at(&note->bytes, 8, 1); /* NT_VERSION */
        memcpy(note->bytes.data + 12, owner, strlen(owner) + 1);
        write_u32_at(&note->bytes, 20, netbsd ? 1000000000 : 0); /* NetBSD 10.0 */
    }
    add_bsd_segment(layout, note, PT_NOTE, 4);
    if (netbsd) {
        add_bsd_segment(layout, find_section(layout, ".note.netbsd.pax"), PT_NOTE, 4);
        add_bsd_segment(layout, find_section(layout, ".note.netbsd.march"), PT_NOTE, 4);
    } else {
        add_openbsd_mutable(layout);
        add_bsd_segment(layout, find_section(layout, ".openbsd.randomdata"), PT_OPENBSD_RANDOMIZE, 6);
        add_bsd_segment(layout, find_section(layout, ".openbsd.syscalls"), PT_OPENBSD_SYSCALLS, 4);
    }
}

enum { PREINIT_ARRAY, INIT_ARRAY, FINI_ARRAY, INIT_ARRAY_COUNT };

static const struct {
    const char *name;
    uint8_t address_tag, size_tag, section_type;
} startup_sections[] = {
    [PREINIT_ARRAY] = {".preinit_array", DT_PREINIT_ARRAY, DT_PREINIT_ARRAYSZ, SHT_PREINIT_ARRAY},
    [INIT_ARRAY] = {".init_array", DT_INIT_ARRAY, DT_INIT_ARRAYSZ, SHT_INIT_ARRAY},
    [FINI_ARRAY] = {".fini_array", DT_FINI_ARRAY, DT_FINI_ARRAYSZ, SHT_FINI_ARRAY},
    {".init", DT_INIT, 0, SHT_PROGBITS},
    {".fini", DT_FINI, 0, SHT_PROGBITS},
};

typedef struct {
    uint32_t object, section, order;
    uint16_t priority;
    uint8_t array;
} InitContribution;

static unsigned init_array_kind(const char *name, uint16_t *priority) {
    unsigned index;
    for (index = 0; index < INIT_ARRAY_COUNT; index++) {
        const char *prefix = startup_sections[index].name;
        size_t length = strlen(prefix);
        if (strncmp(name, prefix, length) || (name[length] && name[length] != '.')) continue;
        *priority = UINT16_MAX;
        if (name[length] == '.') {
            const char *suffix = name + length + 1;
            char *end;
            unsigned long number = strtoul(suffix, &end, 10);
            if (end != suffix && !*end && number <= UINT16_MAX) *priority = (uint16_t)number;
        }
        break;
    }
    return index;
}

static int compare_init_priority(const void *left, const void *right) {
    const InitContribution *a = left, *b = right;
    if (a->priority != b->priority) return (int)a->priority - (int)b->priority;
    return (a->order > b->order) - (a->order < b->order);
}

static void merge_elf_section(Layout *layout, LinkObject *object, uint32_t index, const char *name) {
    ObjSection *section = &object->object.sections.data[index];
    uint32_t alignment = section->align ? section->align : 1;
    bool nobits = (section->flags & OBJ_SECTION_NOBITS) != 0;
    MapSlot *slot = map_name(layout->linker->arena, &layout->input_sections[nobits], name);
    OutSection *out;
    if (slot->value) {
        out = &layout->sections.data[slot->value - 1];
        out->flags |= section->flags;
        if (alignment > out->align) out->align = alignment;
    } else {
        out = new_section(layout, name, section->flags, alignment);
        out->nobits = nobits;
        slot->value = layout->sections.length;
    }
    object->section_output[index] = (uint32_t)(out - layout->sections.data);
    if (out->nobits) {
        out->nobits_size = round_up(out->nobits_size, alignment);
        object->section_address[index] = out->nobits_size;
        out->nobits_size += section->nobits_size;
    } else {
        buffer_align(&out->bytes, alignment);
        object->section_address[index] = out->bytes.length;
        buffer_put(&out->bytes, section->data.data, section->data.length);
    }
}

/* Input addresses remain section offsets until the segment layout is final. */
static void merge_sections(Layout *layout) {
    typedef struct { uint32_t object, section; } InputSection;
    VECTOR(InitContribution) arrays = {0};
    VECTOR(InputSection) frame_ends = {0}, tbss = {0};
    uint32_t object_index, index;
    for (object_index = 0; object_index < layout->linker->objects.length; object_index++) {
        LinkObject *link_object = &layout->linker->objects.data[object_index];
        Object *object = &link_object->object;
        uint32_t section_index;
        if (object->executable_stack) layout->executable_stack = true;
        for (section_index = 0; section_index < object->sections.length; section_index++) {
            ObjSection *section = &object->sections.data[section_index];
            InitContribution contribution = {object_index, section_index, arrays.length, 0, 0};
            if (section->flags & OBJ_SECTION_DISCARDED) continue;
            InputSection input = {object_index, section_index};
            if (section->flags & OBJ_SECTION_TLS) {
                link_object->section_output[section_index] = LINK_NO_SLOT;
                if (section->align > layout->tls_align) layout->tls_align = section->align;
                if (section->flags & OBJ_SECTION_NOBITS) {
                    VECTOR_PUSH(layout->linker->arena, tbss, input);
                } else {
                    buffer_align(&layout->tdata_bytes, section->align);
                    link_object->section_address[section_index] = layout->tdata_bytes.length;
                    buffer_put(&layout->tdata_bytes, section->data.data, section->data.length);
                }
                continue;
            }
            if ((layout->machine == ELF_MACHINE_RISCV || uses_bsd_startup(layout)) &&
                !strcmp(section->name, ".eh_frame") &&
                section->data.length == 4 && !section->relocs.length && !memcmp(section->data.data, "\0\0\0\0", 4)) {
                VECTOR_PUSH(layout->linker->arena, frame_ends, input);
                continue;
            }
            contribution.array = (uint8_t)init_array_kind(section->name, &contribution.priority);
            if (contribution.array < INIT_ARRAY_COUNT) {
                VECTOR_PUSH(layout->linker->arena, arrays, contribution);
            } else {
                merge_elf_section(layout, link_object, section_index, section->name);
            }
        }
    }
    if (arrays.length > 1) qsort(arrays.data, arrays.length, sizeof *arrays.data, compare_init_priority);
    for (index = 0; index < arrays.length; index++) {
        const InitContribution *input = &arrays.data[index];
        LinkObject *object = &layout->linker->objects.data[input->object];
        const ObjSection *section = &object->object.sections.data[input->section];
        const char *name = startup_sections[input->array].name;
        OutSection *output = find_section(layout, name);
        if (section->flags & (OBJ_SECTION_NOBITS | OBJ_SECTION_EXEC) || section->data.length % word_size(layout) ||
            (output && section->align && output->bytes.length % section->align)) {
            layout->linker->error = "invalid ELF initialization array contribution";
            return;
        }
        if (input->array == PREINIT_ARRAY && layout->shared && section->data.length) {
            layout->linker->error = "an ELF preinit array requires an executable";
            return;
        }
        merge_elf_section(layout, object, input->section, name);
    }
    /* Archive members are discovered after the explicit crtend object. */
    for (index = 0; index < frame_ends.length; index++) {
        const InputSection *end = &frame_ends.data[index];
        merge_elf_section(layout, &layout->linker->objects.data[end->object], end->section, ".eh_frame");
    }

    /* The zero-filled tail follows the initialized TLS template. */
    layout->tdata_size = layout->tdata_bytes.length;
    for (index = 0; index < tbss.length; index++) {
        InputSection input = tbss.data[index];
        LinkObject *object = &layout->linker->objects.data[input.object];
        const ObjSection *section = &object->object.sections.data[input.section];
        uint64_t offset = round_up(layout->tdata_size + layout->tbss_size, section->align);
        object->section_address[input.section] = offset;
        layout->tbss_size = offset - layout->tdata_size + section->nobits_size;
    }
}

static bool exported_definition(const Layout *layout, const GlobalSymbol *global) {
    return (layout->shared || global->imported_by_library) && !global->synthetic && !global->hidden &&
           (global->kind == GSYM_DEFINED || global->kind == GSYM_COMMON);
}

static bool preemptible_definition(const Layout *layout, const GlobalSymbol *global) {
    return layout->shared && (layout->machine == ELF_MACHINE_ARM64 || layout->machine == ELF_MACHINE_RISCV) &&
           global && !global->protected_definition &&
           exported_definition(layout, global);
}

typedef struct {
    Reference ref;
    const GlobalSymbol *global;
    uint64_t address;
    int64_t tls_offset;
    bool tls, ifunc, dynamic, weak;
    bool relative, bind; /* Needs the image base or a loader symbol lookup. */
} Resolved;

static bool global_has_base(const Linker *linker, const GlobalSymbol *global) {
    if (global->synthetic) return global->address != 0;
    if (global->kind == GSYM_COMMON || global->kind == GSYM_COPY) return true;
    if (global->kind != GSYM_DEFINED) return false;
    const Object *object = &linker->objects.data[global->object_index].object;
    return object->symbols.data[global->symbol_index].section != OBJ_ABS;
}

/* Called after addresses are final. TLS offsets stay relative to the template. */
static Resolved resolve_reference(const Layout *layout, Reference ref) {
    Resolved result = {.ref = ref};
    if (ref.got_kind == GOT_TLS_MODULE) return result;
    const GlobalSymbol *global = reference_global(layout->linker, &ref);
    if (global) {
        result.global = global;
        result.address = global->address;
        result.tls = global->is_tls;
        result.tls_offset = global->tls_offset;
        result.ifunc = global->ifunc;
        result.dynamic = global->kind == GSYM_DYNAMIC;
        result.weak = global->kind == GSYM_UNDEFINED && !global->strong_reference;
        result.relative = layout->shared && global_has_base(layout->linker, global);
        result.bind = result.dynamic || (!result.tls && (preemptible_definition(layout, global) ||
                      (result.relative && global->dynamic_index && !global->protected_definition &&
                       !global->function && (global->kind == GSYM_DEFINED || global->kind == GSYM_COMMON))));
    } else {
        const LinkObject *input = &layout->linker->objects.data[ref.object_index];
        const ObjSymbol *symbol = &input->object.symbols.data[ref.symbol_index];
        result.ifunc = (symbol->flags & OBJ_SYMBOL_IFUNC) != 0;
        result.address = symbol->offset;
        if (symbol->section != OBJ_ABS) {
            result.relative = layout->shared;
            result.address += input->section_address[symbol->section];
            if (input->object.sections.data[symbol->section].flags & OBJ_SECTION_TLS) {
                result.tls = true;
                result.tls_offset = (int64_t)result.address - (int64_t)tls_block_size(layout);
                result.address = 0;
            }
        }
    }
    return result;
}

static void record_dynamic_relocation(Layout *layout, uint64_t address, uint32_t symbol, uint32_t type,
                                      uint64_t addend) {
    DynamicRelocation relocation = {vaddr_of(layout, address), addend, symbol, type, false};
    VECTOR_PUSH(layout->linker->arena, layout->dynamic_relocations, relocation);
}

static uint32_t append_got_slot(Layout *layout, GotSlot slot) {
    uint32_t index = layout->got.length;
    VECTOR_PUSH(layout->linker->arena, layout->got, slot);
    if (slot.got_kind == GOT_TLS_INDEX || slot.got_kind == GOT_TLS_MODULE || slot.got_kind == GOT_TLSDESC) {
        GotSlot tail = {0};
        tail.got_kind = GOT_RESERVED;
        VECTOR_PUSH(layout->linker->arena, layout->got, tail);
    }
    return index;
}

/* Use the same slot classification when reserving and patching entries. */
static LinkSlot relocation_slot(uint8_t kind) {
    switch (kind) {
    case OBJ_REL_GOT_ENTRY32: case OBJ_REL_GOT_ENTRY64:
    case OBJ_REL_GOT32: case OBJ_REL_GOT64:
    case OBJ_REL_ARM64_GOT_PAGE: case OBJ_REL_ARM64_GOT_LO12:
    case OBJ_REL_RISCV_GOT_HI20:
        return GOT_ADDRESS;
    case OBJ_REL_GOTTPOFF: case OBJ_REL_GOTTPOFF_ABS32:
    case OBJ_REL_ARM64_TLS_IE_PAGE: case OBJ_REL_ARM64_TLS_IE_LO12:
    case OBJ_REL_ARM64_TLS_IE_LITERAL: case OBJ_REL_RISCV_TLS_GOT_HI20:
        return GOT_TPOFF;
    case OBJ_REL_GOT_NEGATED_TPOFF:
        return GOT_NEGATED_TPOFF;
    case OBJ_REL_TLSGD: case OBJ_REL_TLSGD32: case OBJ_REL_RISCV_TLS_GD_HI20:
        return GOT_TLS_INDEX;
    case OBJ_REL_TLSDESC: case OBJ_REL_ARM64_TLSDESC_LITERAL:
    case OBJ_REL_ARM64_TLSDESC_ADR: case OBJ_REL_ARM64_TLSDESC_PAGE:
    case OBJ_REL_ARM64_TLSDESC_LOAD: case OBJ_REL_ARM64_TLSDESC_ADD:
        return GOT_TLSDESC;
    default:
        return LINK_SLOT_COUNT;
    }
}

static uint32_t *reference_slot(Linker *linker, const Reference *target, LinkSlot kind) {
    GlobalSymbol *global = reference_global(linker, target);
    if (global) return &global->slots[kind];
    return linker_local_slot(&linker->objects.data[target->object_index], target->symbol_index, kind);
}

static uint32_t ensure_got_slot(Layout *layout, Reference target, LinkSlot kind) {
    uint32_t *slot = reference_slot(layout->linker, &target, kind);
    if (*slot == LINK_NO_SLOT) {
        target.got_kind = (uint8_t)kind;
        *slot = append_got_slot(layout, target);
    }
    return *slot;
}

static bool direct_data_reference(const Layout *layout, const ObjSection *section, uint8_t kind) {
    switch (kind) {
    case OBJ_REL_PC32:
    case OBJ_REL_PC64:
    case OBJ_REL_GOTOFF32:
    case OBJ_REL_GOTOFF64:
    case OBJ_REL_ABS32_SIGNED:
    case OBJ_REL_ARM64_ADR21:
    case OBJ_REL_ARM64_ADRP:
    case OBJ_REL_ARM64_ADRP_NC:
    case OBJ_REL_ARM64_LO12:
    case OBJ_REL_ARM64_LO12_16:
    case OBJ_REL_ARM64_LO12_32:
    case OBJ_REL_ARM64_LO12_64:
    case OBJ_REL_ARM64_LO12_128:
    case OBJ_REL_ARM64_BRANCH19:
    case OBJ_REL_ARM64_PREL64:
    case OBJ_REL_ARM64_PREL16:
    case OBJ_REL_RISCV_PCREL_HI20:
    case OBJ_REL_RISCV_HI20:
    case OBJ_REL_RISCV_LO12_I:
    case OBJ_REL_RISCV_LO12_S:
        return true;
    case OBJ_REL_ABS32:
        return !layout->elf32 || !(section->flags & OBJ_SECTION_WRITE);
    case OBJ_REL_ABS64:
        return !(section->flags & OBJ_SECTION_WRITE);
    default:
        return false;
    }
}

static bool canonical_ifunc(const Layout *layout, const Reference *reference) {
    if (!layout->iplt.length) return false;
    uint32_t index = *reference_slot(layout->linker, reference, IPLT_STUB);
    return index != LINK_NO_SLOT && layout->iplt.data[index].canonical;
}

static void ensure_iplt(Layout *layout, Reference target, bool canonical) {
    uint32_t *index = reference_slot(layout->linker, &target, IPLT_STUB);
    if (*index == LINK_NO_SLOT) {
        IpltStub stub = {.target = target, .canonical = canonical};
        *index = layout->iplt.length;
        VECTOR_PUSH(layout->linker->arena, layout->iplt, stub);
    } else {
        layout->iplt.data[*index].canonical |= canonical;
    }
}

static void prepare_iplt_slots(Layout *layout) {
    uint32_t index;
    for (index = 0; index < layout->iplt.length; index++) {
        IpltStub *stub = &layout->iplt.data[index];
        Reference target = stub->target;
        if (stub->canonical) {
            /* A normal GOT entry may expose the stub address without becoming its jump slot. */
            target.got_kind = GOT_IFUNC_RESOLVER;
            stub->resolver_slot = append_got_slot(layout, target);
        } else {
            stub->resolver_slot = ensure_got_slot(layout, target, GOT_ADDRESS);
        }
    }
}

static const char *discover_relocation(Layout *layout, uint32_t object_index, const ObjSection *section,
                                       const ObjReloc *reloc) {
    Linker *linker = layout->linker;
    const Object *object = &linker->objects.data[object_index].object;
    const ObjSymbol *symbol = &object->symbols.data[reloc->symbol];
    Reference target = {.object_index = object_index, .symbol_index = reloc->symbol};
    GlobalSymbol *global = reference_global(linker, &target);
    bool ifunc = global ? global->ifunc : (symbol->flags & OBJ_SYMBOL_IFUNC) != 0;
    uint8_t kind = reloc->kind;
    bool pointer = kind == (layout->elf32 ? OBJ_REL_ABS32 : OBJ_REL_ABS64);
    if (pointer) layout->absolute_relocations++;
    if (kind == OBJ_REL_TLSLD || kind == OBJ_REL_TLSLD32) {
        if (layout->tls_module_slot == LINK_NO_SLOT)
            layout->tls_module_slot = append_got_slot(layout, (GotSlot){.got_kind = GOT_TLS_MODULE});
        return NULL;
    }
    if (!global) {
        if (symbol->section >= object->sections.length && symbol->section != OBJ_ABS)
            return "ELF relocation refers to an undefined local symbol";
        if (link_section_discarded(object, symbol->section))
            return "ELF relocation refers to a local symbol in a discarded COMDAT";
    } else {
        global->referenced = true;
        if (!layout->shared && global->kind == GSYM_DYNAMIC && !global->function && !global->is_tls &&
            direct_data_reference(layout, section, kind)) {
            if (!global->storage_size) return "a copy relocation requires a sized, preemptible ELF data export";
            global->kind = GSYM_COPY;
        }
    }
    if (ifunc) {
        layout->has_ifunc = true;
        if (kind == OBJ_REL_GOTOFF32 || kind == OBJ_REL_GOTOFF64)
            return "an IFUNC address requires a GOT slot or a writable pointer";
        if (!layout->shared && !layout->dynamic_linked) {
            bool direct = pointer || kind == OBJ_REL_ABS32 || kind == OBJ_REL_ABS32_SIGNED;
            if (direct && !reloc->addend && !(section->flags & OBJ_SECTION_TLS) &&
                (!pointer || !(section->flags & OBJ_SECTION_WRITE)))
                ensure_iplt(layout, target, true);
            else if (pointer)
                VECTOR_PUSH(linker->arena, layout->ifunc_pointers, target);
        }
    }
    LinkSlot slot = relocation_slot(kind);
    if (slot != LINK_SLOT_COUNT) {
        ensure_got_slot(layout, target, slot);
        return NULL;
    }
    switch (kind) {
    case OBJ_REL_GOTOFF32: case OBJ_REL_GOTOFF64:
    case OBJ_REL_GOTPC32: case OBJ_REL_GOTPC64:
        layout->needs_got_base = true;
        break;
    case OBJ_REL_ARM64_CALL26: case OBJ_REL_ARM64_JUMP26:
    case OBJ_REL_RISCV_CALL: case OBJ_REL_RISCV_JAL:
    case OBJ_REL_PLTOFF64: case OBJ_REL_PLT32:
    case OBJ_REL_PC64: case OBJ_REL_PC32:
        if (kind == OBJ_REL_PLTOFF64) layout->needs_got_base = true;
        if (global && (global->kind == GSYM_DYNAMIC ||
                       (global->function && !ifunc && preemptible_definition(layout, global)))) {
            if (kind == OBJ_REL_PC32 || kind == OBJ_REL_PC64)
                return "a direct (non-PLT) reference to a dynamically-linked symbol is not supported";
            if (global->dyn_plt_stub == LINK_NO_SLOT) {
                ensure_got_slot(layout, target, GOT_ADDRESS);
                VECTOR_PUSH(linker->arena, layout->plt, target);
                global->dyn_plt_stub = layout->plt.length - 1;
            }
        } else if (ifunc) {
            ensure_iplt(layout, target, false);
        }
        break;
    }
    return NULL;
}

static const char *discover_got_iplt(Layout *layout) {
    Linker *linker = layout->linker;
    for (uint32_t index = 0; index < linker->objects.length; index++) {
        const Object *object = &linker->objects.data[index].object;
        for (uint32_t part = 0; part < object->sections.length; part++) {
            const ObjSection *section = &object->sections.data[part];
            if (section->flags & OBJ_SECTION_DISCARDED) continue;
            for (uint32_t item = 0; item < section->relocs.length; item++) {
                const char *error = discover_relocation(layout, index, section, &section->relocs.data[item]);
                if (error) return error;
            }
        }
    }
    return NULL;
}

/* Allocate writable storage for tentative definitions and copied data. */
static void prepare_global_storage(Layout *layout) {
    Linker *linker = layout->linker;
    uint32_t index;
    uint64_t cursor = 0;
    uint32_t max_align = 1;
    bool any = false;
    layout->common_section = LINK_NO_SLOT;
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *global = &linker->globals.data[index];
        uint64_t align;
        layout->has_ifunc |= global->ifunc;
        if (global->kind != GSYM_COMMON && global->kind != GSYM_COPY) continue;
        if (global->kind == GSYM_COPY && global->copy_leader != index) continue;
        any = true;
        align = global->storage_align ? global->storage_align : 1;
        if (align > max_align) max_align = (uint32_t)align;
        cursor = round_up(cursor, align);
        global->address = cursor; /* relative for now -- resolve_global_addresses adds .bss.common's own vaddr */
        cursor += global->storage_size;
    }
    if (any) {
        OutSection *common = new_section(layout, ".bss.common", OBJ_SECTION_WRITE, max_align);
        common->nobits = true;
        common->nobits_size = cursor;
        layout->common_section = (uint32_t)(common - layout->sections.data);
    }
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *global = &linker->globals.data[index];
        if (global->kind == GSYM_COPY) global->address = linker->globals.data[global->copy_leader].address;
    }
}

static unsigned plt_entry_size(const Layout *layout) {
    return layout->machine == ELF_MACHINE_ARM64 || layout->machine == ELF_MACHINE_RISCV ? 12 : 6;
}

static unsigned iplt_entry_size(const Layout *layout) {
    return layout->elf32 && layout->shared ? 15 : plt_entry_size(layout);
}

static uint64_t iplt_address(const Layout *layout, const Reference *reference) {
    uint32_t slot = *reference_slot(layout->linker, reference, IPLT_STUB);
    return layout->sections.data[layout->iplt_section].vaddr + (uint64_t)slot * iplt_entry_size(layout);
}

static void size_synthetic_sections(Layout *layout) {
    Linker *linker = layout->linker;
    uint32_t index;
    size_t relocations = 0;
    bool static_image = !layout->shared && !layout->dynamic_linked;
    for (index = 0; index < layout->ifunc_pointers.length; index++)
        if (!canonical_ifunc(layout, &layout->ifunc_pointers.data[index])) relocations++;

    layout->has_tls = layout->tdata_size + layout->tbss_size > 0;
    if (layout->has_tls) {
        OutSection *tls = new_section(layout, ".tdata", OBJ_SECTION_WRITE, (uint32_t)layout->tls_align);
        tls->bytes = layout->tdata_bytes;
        layout->tdata_bytes = (Buffer){0};
        layout->tls_section = (uint32_t)(tls - layout->sections.data);
    }

    layout->got_section = LINK_NO_SLOT;
    if (layout->got.length || layout->needs_got_base) {
        unsigned width = word_size(layout);
        OutSection *got = new_section(layout, ".got", OBJ_SECTION_WRITE, width);
        buffer_zero(&got->bytes, (size_t)(layout->got.length ? layout->got.length : 1) * width);
        layout->got_section = (uint32_t)(got - layout->sections.data);
    }

    layout->tls_desc_section = LINK_NO_SLOT;
    for (index = 0; index < layout->got.length; index++) {
        const GotSlot *slot = &layout->got.data[index];
        if (slot->got_kind == GOT_TLSDESC && layout->tls_desc_section == LINK_NO_SLOT && static_image) {
            bool arm64 = layout->machine == ELF_MACHINE_ARM64;
            OutSection *resolver = new_section(layout, "@tlsdesc", OBJ_SECTION_EXEC, arm64 ? 4 : 1);
            /* The resolver returns the descriptor's thread-pointer offset. */
            if (arm64) buffer_put(&resolver->bytes, "\x00\x04\x40\xf9\xc0\x03\x5f\xd6", 8); /* ldr x0, [x0, #8]; ret */
            else if (layout->elf32) buffer_put(&resolver->bytes, "\x8b\x40\x04\xc3", 4);
            else buffer_put(&resolver->bytes, "\x48\x8b\x40\x08\xc3", 5);
            layout->tls_desc_section = (uint32_t)(resolver - layout->sections.data);
        }
        if (!static_image) continue;
        if (slot->got_kind == GOT_IFUNC_RESOLVER) {
            relocations++;
            continue;
        }
        if (slot->got_kind != GOT_ADDRESS || canonical_ifunc(layout, slot)) continue;
        const GlobalSymbol *global = reference_global(linker, slot);
        if (global) {
            if (global->ifunc) relocations++;
        } else {
            const Object *object = &linker->objects.data[slot->object_index].object;
            if (object->symbols.data[slot->symbol_index].flags & OBJ_SYMBOL_IFUNC) relocations++;
        }
    }

    layout->iplt_section = LINK_NO_SLOT;
    if (layout->iplt.length) {
        OutSection *iplt = new_section(layout, ".iplt", OBJ_SECTION_EXEC, plt_entry_size(layout) == 12 ? 4 : 1);
        buffer_zero(&iplt->bytes, (size_t)layout->iplt.length * iplt_entry_size(layout));
        layout->iplt_section = (uint32_t)(iplt - layout->sections.data);
    }

    if (relocations && static_image) {
        OutSection *table = new_section(layout, "@iplt_relocs", 0, word_size(layout));
        buffer_zero(&table->bytes, relocations * elf_reloc_size(layout->elf32));
        layout->iplt_reloc_section = (uint32_t)(table - layout->sections.data);
    }
}

/* The standard SysV ELF symbol-name hash (used by .hash/DT_HASH below). */
static uint32_t elf_hash(const char *name) {
    uint32_t h = 0, g;
    while (*name) {
        h = (h << 4) + (uint8_t)*name++;
        g = h & 0xf0000000u;
        if (g) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

static void size_dynamic_sections(Layout *layout) {
    Linker *linker = layout->linker;
    OutSection *dynstr, *dynsym, *hash, *dynamic;
    uint32_t index, bucket_count, *bucket_heads;
    unsigned width = word_size(layout), relocation_size = elf_reloc_size(layout->elf32);
    size_t relocation_count = layout->absolute_relocations + layout->got.length;
    size_t startup_tags = 0;

    for (index = 0; index < sizeof startup_sections / sizeof *startup_sections; index++) {
        const OutSection *section = find_section(layout, startup_sections[index].name);
        if (section && section->bytes.length) startup_tags += startup_sections[index].size_tag ? 2 : 1;
    }

    if (!layout->shared) {
        const char *interpreter = layout->osabi == ELF_OSABI_FREEBSD ? "/libexec/ld-elf.so.1" :
                                  layout->osabi == ELF_OSABI_NETBSD ? "/usr/libexec/ld.elf_so" :
                                  layout->osabi == ELF_OSABI_OPENBSD ? "/usr/libexec/ld.so" :
                                  layout->machine == ELF_MACHINE_ARM64 ? "/lib/ld-linux-aarch64.so.1" :
                                  layout->machine == ELF_MACHINE_RISCV ? "/lib/ld-linux-riscv64-lp64d.so.1" :
                                  layout->elf32 ? "/lib/ld-linux.so.2" : "/lib64/ld-linux-x86-64.so.2";
        OutSection *interp = new_section(layout, ".interp", 0, 1);
        buffer_put(&interp->bytes, interpreter, strlen(interpreter) + 1);
        layout->interp_section = (uint32_t)(interp - layout->sections.data);
    }

    dynstr = new_section(layout, ".dynstr", 0, 1);
    buffer_zero(&dynstr->bytes, 1);
    for (index = 0; index < linker->shared_libraries.length; index++) {
        const char *name = linker->shared_libraries.data[index].soname;
        VECTOR_PUSH(linker->arena, layout->needed_name_offsets, (uint32_t)dynstr->bytes.length);
        buffer_put(&dynstr->bytes, name, strlen(name) + 1);
    }
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *global = &linker->globals.data[index];
        bool exported = global->kind == GSYM_COPY || exported_definition(layout, global);
        DynamicSymbol symbol;
        if (!exported && global->kind != GSYM_DYNAMIC) continue;
        if (global->kind == GSYM_COPY && global->copy_leader == index) relocation_count++;
        if (layout->elf32 && layout->dynamic_symbols.length == 0xffffffu) {
            linker->error = "ELF32 dynamic symbol index exceeds 24 bits";
            return;
        }
        symbol.global_index = index;
        symbol.name_offset = (uint32_t)dynstr->bytes.length;
        VECTOR_PUSH(linker->arena, layout->dynamic_symbols, symbol);
        global->dynamic_index = layout->dynamic_symbols.length; /* Entry zero is reserved. */
        buffer_put(&dynstr->bytes, global->name, strlen(global->name) + 1);
    }
    layout->dynstr_section = (uint32_t)(dynstr - layout->sections.data);

    dynsym = new_section(layout, ".dynsym", 0, width);
    buffer_zero(&dynsym->bytes, ((size_t)layout->dynamic_symbols.length + 1) * elf_symbol_size(layout->elf32));
    layout->dynsym_section = (uint32_t)(dynsym - layout->sections.data);

    hash = new_section(layout, ".hash", 0, 4);
    bucket_count = layout->dynamic_symbols.length ? layout->dynamic_symbols.length : 1;
    buffer_zero(&hash->bytes, (3 + (size_t)bucket_count + layout->dynamic_symbols.length) * 4);
    write_u32_at(&hash->bytes, 0, bucket_count);
    write_u32_at(&hash->bytes, 4, layout->dynamic_symbols.length + 1);
    bucket_heads = calloc(bucket_count, sizeof *bucket_heads);
    if (!bucket_heads) abort();
    for (index = 0; index < layout->dynamic_symbols.length; index++) {
        const GlobalSymbol *global = &linker->globals.data[layout->dynamic_symbols.data[index].global_index];
        uint32_t bucket;
        /* Lookups through DT_HASH must see exports, even when an undefined
         * TLS symbol carries the same zero st_value as a real definition. */
        if (global->kind == GSYM_DYNAMIC) continue;
        bucket = elf_hash(global->name) % bucket_count;
        write_u32_at(&hash->bytes, (2 + (size_t)bucket) * 4, global->dynamic_index);
        write_u32_at(&hash->bytes, (2 + (size_t)bucket_count + global->dynamic_index) * 4, bucket_heads[bucket]);
        bucket_heads[bucket] = global->dynamic_index;
    }
    free(bucket_heads);
    layout->hash_section = (uint32_t)(hash - layout->sections.data);

    if (layout->plt.length) {
        OutSection *plt = new_section(layout, ".plt", OBJ_SECTION_EXEC, plt_entry_size(layout) == 12 ? 4 : 1);
        buffer_zero(&plt->bytes, (size_t)layout->plt.length * plt_entry_size(layout));
        layout->plt_section = (uint32_t)(plt - layout->sections.data);
        /* Bind normal imports before running resolvers in this image. */
        if (!layout->has_ifunc) {
            OutSection *relocations = new_section(layout, layout->elf32 ? ".rel.plt" : ".rela.plt", 0, width);
            buffer_zero(&relocations->bytes, (size_t)layout->plt.length * relocation_size);
            layout->plt_reloc_section = (uint32_t)(relocations - layout->sections.data);
        }
    }

    /* Reserve space before assigning addresses. The dynamic table gives
     * the actual length once pointer and GOT relocations are known. */
    if (relocation_count) {
        OutSection *relocations = new_section(layout, layout->elf32 ? ".rel.dyn" : ".rela.dyn", 0, width);
        buffer_zero(&relocations->bytes, relocation_count * relocation_size);
        layout->dyn_reloc_section = (uint32_t)(relocations - layout->sections.data);
    }
    dynamic = new_section(layout, ".dynamic", OBJ_SECTION_WRITE, width);
    buffer_zero(&dynamic->bytes,
                (8 + uses_bsd_startup(layout) + startup_tags +
                 (size_t)linker->shared_libraries.length + (layout->plt.length ? 4 : 0) +
                 (relocation_count ? 3 : 0)) * 2 * width);
    layout->dynamic_section = (uint32_t)(dynamic - layout->sections.data);
}

/* Lays every merged section out into two PT_LOAD segments: everything not
 * WRITE-flagged (code, read-only data, the .iplt stubs, the plain
 * read-only @rela_iplt table) first, read+exec, starting right after the
 * ELF header and program headers; then, page-aligned, everything
 * WRITE-flagged (data, .got, the TLS image template, .bss.common), NOBITS
 * (.bss-like) sections sorted last within that group so the segment's
 * p_filesz can stop before them while p_memsz still covers them. */
static void assign_addresses(Layout *layout) {
    uint32_t index;
    uint64_t addr;

    /* Reserve the writable header until we know the final data and BSS sizes. */
    layout->header_size = elf_header_size(layout->elf32) +
                          elf_program_header_size(layout->elf32) * program_header_count(layout, true);
    addr = LOAD_BASE + layout->header_size;

    layout->text_vaddr = addr;
    for (index = 0; index < layout->sections.length; index++) {
        OutSection *section = &layout->sections.data[index];
        if (section->flags & OBJ_SECTION_WRITE) continue;
        addr = round_up(addr, section->align);
        section->vaddr = addr;
        addr += section->nobits ? section->nobits_size : section->bytes.length;
    }
    layout->text_size = addr - layout->text_vaddr;

    addr = round_up(addr, segment_alignment(layout));
    layout->data_vaddr = addr;
    for (index = 0; index < layout->sections.length; index++) {
        OutSection *section = &layout->sections.data[index];
        if (!(section->flags & OBJ_SECTION_WRITE) || section->nobits) continue;
        addr = round_up(addr, section->align);
        section->vaddr = addr;
        addr += section->bytes.length;
    }
    layout->data_filesz = addr - layout->data_vaddr;
    for (index = 0; index < layout->sections.length; index++) {
        OutSection *section = &layout->sections.data[index];
        if (!(section->flags & OBJ_SECTION_WRITE) || !section->nobits) continue;
        addr = round_up(addr, section->align);
        section->vaddr = addr;
        addr += section->nobits_size;
    }
    layout->data_memsz = addr - layout->data_vaddr;
}

static void finalize_section_addresses(Layout *layout) {
    uint32_t object_index, section_index;
    for (object_index = 0; object_index < layout->linker->objects.length; object_index++) {
        LinkObject *link_object = &layout->linker->objects.data[object_index];
        Object *object = &link_object->object;
        for (section_index = 0; section_index < object->sections.length; section_index++) {
            if (object->sections.data[section_index].flags & (OBJ_SECTION_TLS | OBJ_SECTION_DISCARDED)) continue;
            link_object->section_address[section_index] +=
                layout->sections.data[link_object->section_output[section_index]].vaddr;
        }
    }
}

/* A reserved name the linker itself defines, if nothing else already gives
 * it a real (non-weak) definition -- the handful of symbols glibc's own
 * precompiled startup code expects to find by exactly these names: the base
 * of the GOT, the bracketing ends of the IRELATIVE/init/fini tables, and the
 * conventional end-of-data markers. Must run after assign_addresses (every
 * address used here is already final) and before resolve_global_addresses
 * (which must not try to re-derive one of these from a backing object that
 * does not exist). */
static void define_synthetic(Linker *linker, const char *name, uint64_t address) {
    GlobalSymbol *global = linker_global(linker, name);
    if (global->kind == GSYM_DEFINED && !global->weak) return; /* a real definition always wins */
    global->kind = GSYM_DEFINED;
    global->weak = false;
    global->synthetic = true;
    global->address = address;
    global->is_tls = false;
    global->function = false;
    global->ifunc = false;
}

static void inject_synthetic_globals(Layout *layout) {
    Linker *linker = layout->linker;
    GlobalSymbol *tls_base = linker_lookup(linker, "_TLS_MODULE_BASE_");
    const OutSection *iplt = layout->iplt_reloc_section != LINK_NO_SLOT ?
                             &layout->sections.data[layout->iplt_reloc_section] : NULL;
    OutSection *section;
    if (tls_base && tls_base->kind == GSYM_UNDEFINED && tls_base->slots[GOT_TLSDESC] != LINK_NO_SLOT) {
        define_synthetic(linker, "_TLS_MODULE_BASE_", 0);
        tls_base->is_tls = true;
        tls_base->tls_offset = -(int64_t)tls_block_size(layout);
    }
    define_synthetic(linker, "__ehdr_start", LOAD_BASE);
    define_synthetic(linker, "__executable_start", LOAD_BASE);
    if (layout->machine == ELF_MACHINE_RISCV) {
        if (!layout->shared) {
            const OutSection *small_data = find_section(layout, ".sdata");
            define_synthetic(linker, "__global_pointer$", (small_data ? small_data->vaddr : layout->data_vaddr) + 0x800);
        }
    }
    if (layout->shared || layout->dynamic_linked)
        define_synthetic(linker, "_DYNAMIC", layout->sections.data[layout->dynamic_section].vaddr);
    define_synthetic(linker, "_GLOBAL_OFFSET_TABLE_",
                     layout->got_section != LINK_NO_SLOT ? layout->sections.data[layout->got_section].vaddr : 0);
    define_synthetic(linker, layout->elf32 ? "__rel_iplt_start" : "__rela_iplt_start", iplt ? iplt->vaddr : 0);
    define_synthetic(linker, layout->elf32 ? "__rel_iplt_end" : "__rela_iplt_end",
                     iplt ? iplt->vaddr + iplt->bytes.length : 0);
    section = find_section(layout, ".init_array");
    define_synthetic(linker, "__init_array_start", section ? section->vaddr : 0);
    define_synthetic(linker, "__init_array_end", section ? section->vaddr + section->bytes.length : 0);
    section = find_section(layout, ".fini_array");
    define_synthetic(linker, "__fini_array_start", section ? section->vaddr : 0);
    define_synthetic(linker, "__fini_array_end", section ? section->vaddr + section->bytes.length : 0);
    section = find_section(layout, ".preinit_array");
    define_synthetic(linker, "__preinit_array_start", section ? section->vaddr : 0);
    define_synthetic(linker, "__preinit_array_end", section ? section->vaddr + section->bytes.length : 0);
    define_synthetic(linker, "_edata", layout->data_vaddr + layout->data_filesz);
    define_synthetic(linker, "edata", layout->data_vaddr + layout->data_filesz);
    define_synthetic(linker, "__bss_start", layout->data_vaddr + layout->data_filesz);
    define_synthetic(linker, "_end", layout->data_vaddr + layout->data_memsz);
    define_synthetic(linker, "end", layout->data_vaddr + layout->data_memsz);
}

static void resolve_global_addresses(Layout *layout) {
    Linker *linker = layout->linker;
    uint32_t index;
    for (index = 0; index < linker->globals.length; index++) {
        GlobalSymbol *global = &linker->globals.data[index];
        if (global->synthetic) continue; /* inject_synthetic_globals already finished this one */
        if (global->kind == GSYM_DEFINED) {
            LinkObject *link_object = &linker->objects.data[global->object_index];
            Object *object = &link_object->object;
            ObjSymbol *symbol = &object->symbols.data[global->symbol_index];
            if (symbol->section == OBJ_ABS) {
                global->address = symbol->offset;
                global->is_tls = false;
            } else if (object->sections.data[symbol->section].flags & OBJ_SECTION_TLS) {
                uint64_t total = tls_block_size(layout);
                global->is_tls = true;
                global->tls_offset =
                    (int64_t)(link_object->section_address[symbol->section] + symbol->offset) - (int64_t)total;
            } else {
                global->is_tls = false;
                global->address = link_object->section_address[symbol->section] + symbol->offset;
            }
        } else if (global->kind == GSYM_COMMON || global->kind == GSYM_COPY) {
            global->is_tls = false;
            global->address += layout->sections.data[layout->common_section].vaddr;
        } else if (global->kind == GSYM_DYNAMIC) {
            /* No real address at link time at all: the real dynamic linker
             * fills this symbol's GOT slot (and, if it has one, .plt stub)
             * once it loads the real library at runtime -- see
             * fill_dynlink_content. Nothing besides a GOT/PLT reference ever
             * reads `address` for one of these (discover_got_iplt already
             * rejected a direct, non-GOT/PLT reference with a clear error). */
            global->address = 0;
        } else if (global->weak || !global->referenced) {
            /* Weak: allowed to stay undefined by definition. Unreferenced:
             * only present in some object's symbol table because of a
             * relocation this linker drops along with its section (.eh_frame
             * and kin -- no debug/unwind support, by design); nothing that
             * survives into the output ever reads this address, so there is
             * nothing real to error about. */
            global->address = 0;
            global->is_tls = false;
        } else if (!linker->error) {
            linker->error = arena_printf(linker->arena, "undefined reference to `%s'", global->name);
        }
    }
}

static void write_dynamic_relocation(const Layout *layout, Buffer *relocations, size_t index,
                                     const DynamicRelocation *relocation) {
    unsigned width = word_size(layout);
    size_t offset = index * elf_reloc_size(layout->elf32);
    uint64_t info = (uint64_t)relocation->symbol << (layout->elf32 ? 8 : 32) | relocation->type;
    write_word(layout, relocations, offset, relocation->location);
    write_word(layout, relocations, offset + width, info);
    if (!layout->elf32) write_u64_at(relocations, offset + 2 * width, relocation->addend);
}

static void relocate_ifunc(Layout *layout, const Reference *reference, Buffer *destination, size_t offset,
                           uint64_t location, uint64_t resolver, uint32_t symbolic_type) {
    Linker *linker = layout->linker;
    const GlobalSymbol *global = reference_global(linker, reference);
    DynamicRelocation relocation = {vaddr_of(layout, location), vaddr_of(layout, resolver), 0,
                                    layout->runtime->irelative, true};
    if (layout->shared || layout->dynamic_linked) {
        if (global && global->dynamic_index && !global->protected_definition) {
            relocation.symbol = global->dynamic_index;
            relocation.type = symbolic_type;
            relocation.addend = 0;
        }
        VECTOR_PUSH(linker->arena, layout->dynamic_relocations, relocation);
    } else {
        Buffer *table = &layout->sections.data[layout->iplt_reloc_section].bytes;
        write_dynamic_relocation(layout, table, layout->iplt_relocations++, &relocation);
    }
    write_word(layout, destination, offset, layout->elf32 ? relocation.addend : 0);
}

static const char *write_plt_jump(const Layout *layout, OutSection *section, uint32_t index, uint64_t slot) {
    size_t offset = (size_t)index * plt_entry_size(layout);
    uint8_t *bytes = (uint8_t *)section->bytes.data + offset;
    if (layout->machine == ELF_MACHINE_ARM64)
        return link_arm64_stub(section->bytes.data + offset, section->vaddr + offset, slot, true);
    if (layout->machine == ELF_MACHINE_RISCV) {
        uint64_t displacement = slot - (section->vaddr + offset);
        const char *error;
        /* t3 is a caller-saved scratch register used by the RISC-V PLT. */
        put_u32(bytes, 0x00000e17u); /* auipc t3 */
        put_u32(bytes + 4, 0x000e3e03u); /* ld t3, (t3) */
        put_u32(bytes + 8, 0x000e0067u); /* jr t3 */
        error = riscv64_apply_relocation((char *)bytes, OBJ_REL_RISCV_PCREL_HI20, displacement);
        if (error) return error;
        return riscv64_apply_relocation((char *)bytes + 4, OBJ_REL_RISCV_PCREL_LO12_I, displacement);
    }
    bool got_relative = layout->elf32 && layout->shared;
    uint64_t base = got_relative ? layout->sections.data[layout->got_section].vaddr :
                    layout->elf32 ? 0 : section->vaddr + offset + 6;
    bytes[0] = 0xff;
    bytes[1] = got_relative ? 0xa3 : 0x25; /* GOT address via EBX, absolute, or RIP-relative. */
    put_u32(bytes + 2, (uint32_t)(slot - base));
    return NULL;
}

static const char *fill_synthetic_content(Layout *layout) {
    uint32_t index;
    unsigned width = word_size(layout);
    const RuntimeRelocations *runtime = layout->runtime;
    bool static_image = !layout->shared && !layout->dynamic_linked;
    OutSection *got = layout->got_section != LINK_NO_SLOT ? &layout->sections.data[layout->got_section] : NULL;
    OutSection *iplt = layout->iplt_section != LINK_NO_SLOT ? &layout->sections.data[layout->iplt_section] : NULL;

    for (index = 0; index < layout->got.length; index++) {
        GotSlot *slot = &layout->got.data[index];
        size_t offset = (size_t)index * width;
        uint64_t value, slot_address = got->vaddr + offset;
        if (slot->got_kind == GOT_RESERVED) continue;
        Resolved target = resolve_reference(layout, *slot);
        const GlobalSymbol *global = target.global;
        uint32_t symbol = global ? global->dynamic_index : 0;
        if (slot->got_kind == GOT_TLSDESC) {
            if (!target.tls) return "a TLS descriptor requires a TLS symbol";
            if (static_image) {
                uint64_t thread_offset = layout->machine == ELF_MACHINE_ARM64 ?
                                         arm64_tprel(layout, target.tls_offset) : (uint64_t)target.tls_offset;
                write_word(layout, &got->bytes, offset, layout->sections.data[layout->tls_desc_section].vaddr);
                write_word(layout, &got->bytes, offset + width, thread_offset);
            } else {
                uint64_t addend = symbol ? 0 : (uint64_t)target.tls_offset + tls_block_size(layout);
                record_dynamic_relocation(layout, slot_address, symbol, runtime->tls_descriptor, addend);
                if (layout->elf32) write_word(layout, &got->bytes, offset + width, addend);
            }
            continue;
        }
        if (slot->got_kind == GOT_TLS_INDEX || slot->got_kind == GOT_TLS_MODULE) {
            if (slot->got_kind == GOT_TLS_INDEX && !target.tls)
                return "a General Dynamic TLS relocation requires a TLS symbol";
            if (static_image) {
                if (!layout->elf32) return "dynamic TLS relocations require a dynamic ELF image";
                write_word(layout, &got->bytes, offset, 1); /* The static executable owns module 1. */
            } else {
                record_dynamic_relocation(layout, slot_address, symbol, runtime->tls_module, 0);
            }
            if (symbol)
                record_dynamic_relocation(layout, slot_address + width, symbol, runtime->tls_offset, 0);
            else if (slot->got_kind == GOT_TLS_INDEX) {
                uint64_t module_offset = (uint64_t)target.tls_offset + tls_block_size(layout);
                /* The RV64 DTV points 0x800 bytes beyond the TLS block. */
                if (layout->machine == ELF_MACHINE_RISCV) module_offset -= 0x800;
                write_word(layout, &got->bytes, offset + width, module_offset);
            }
            continue;
        }
        if (slot->got_kind == GOT_TPOFF || slot->got_kind == GOT_NEGATED_TPOFF) {
            bool negated = slot->got_kind == GOT_NEGATED_TPOFF;
            if (!target.tls && static_image && global) {
                if (global->kind == GSYM_UNDEFINED && global->weak) continue; /* The GOT word stays zero. */
            }
            if (!target.tls) return "an Initial Exec TLS relocation requires a TLS symbol";
            value = negated ? 0 - (uint64_t)target.tls_offset : (uint64_t)target.tls_offset;
            if (layout->machine == ELF_MACHINE_ARM64) value = arm64_tprel(layout, target.tls_offset);
            if (layout->machine == ELF_MACHINE_RISCV) value = (uint64_t)target.tls_offset + tls_block_size(layout);
            if (layout->shared || target.dynamic) {
                uint64_t addend = symbol ? 0 : (uint64_t)target.tls_offset + tls_block_size(layout);
                uint32_t type = negated ? 37 /* R_386_TLS_TPOFF32 */ : runtime->tls_thread_offset;
                if (negated) addend = 0 - addend;
                record_dynamic_relocation(layout, slot_address, symbol, type, addend);
                layout->runtime_static_tls = true;
                value = layout->elf32 ? addend : 0;
            }
        } else if (target.ifunc) {
            if (slot->got_kind == GOT_ADDRESS && canonical_ifunc(layout, slot)) {
                value = iplt_address(layout, slot);
            } else {
                relocate_ifunc(layout, slot, &got->bytes, offset, slot_address, target.address, runtime->global_data);
                continue;
            }
        } else if (target.bind) {
            bool jump_slot = global->dyn_plt_stub != LINK_NO_SLOT;
            value = 0;
            if (!jump_slot || layout->plt_reloc_section == LINK_NO_SLOT)
                record_dynamic_relocation(layout, slot_address, global->dynamic_index,
                                          jump_slot ? runtime->jump_slot : runtime->global_data, 0);
        } else {
            value = target.address;
            if (target.relative) {
                value -= LOAD_BASE;
                record_dynamic_relocation(layout, slot_address, 0, runtime->relative, value);
            }
        }
        write_word(layout, &got->bytes, offset, value);
    }

    for (index = 0; index < layout->iplt.length; index++) {
        IpltStub *stub = &layout->iplt.data[index];
        uint64_t got_slot_address = got->vaddr + (uint64_t)stub->resolver_slot * width;
        if (layout->elf32 && layout->shared) {
            size_t offset = (size_t)index * iplt_entry_size(layout);
            uint8_t *bytes = (uint8_t *)iplt->bytes.data + offset;
            uint64_t return_address = iplt->vaddr + offset + 5;
            /* A local call may not carry the GOT base in EBX. Call a PC thunk
             * to put the return address in EAX, then jump via the GOT slot. */
            memcpy(bytes, "\xe8\x06\0\0\0\xff\xa0\0\0\0\0\x8b\x04\x24\xc3", iplt_entry_size(layout));
            put_u32(bytes + 7, (uint32_t)(got_slot_address - return_address));
        } else {
            const char *error = write_plt_jump(layout, iplt, index, got_slot_address);
            if (error) return error;
        }
    }
    return NULL;
}

static void write_dyn_tag(const Layout *layout, Buffer *dynamic, size_t index, uint64_t tag, uint64_t value) {
    unsigned width = word_size(layout);
    write_word(layout, dynamic, index * 2 * width, tag);
    write_word(layout, dynamic, index * 2 * width + width, value);
}

static void fill_dynamic_symbols(Layout *layout) {
    const Linker *linker = layout->linker;
    Buffer *symbols = &layout->sections.data[layout->dynsym_section].bytes;
    uint32_t index;
    for (index = 0; index < layout->dynamic_symbols.length; index++) {
        const DynamicSymbol *symbol = &layout->dynamic_symbols.data[index];
        const GlobalSymbol *global = &linker->globals.data[symbol->global_index];
        bool imported = global->kind == GSYM_DYNAMIC;
        bool weak = imported ? !global->strong_reference : global->weak &&
                    (global->kind != GSYM_COPY || !global->strong_reference);
        ElfSymbol entry = {
            .name = symbol->name_offset, .section = imported ? SHN_UNDEF : 1,
            .binding = weak ? STB_WEAK : STB_GLOBAL,
            .type = global->ifunc ? STT_GNU_IFUNC : global->is_tls ? STT_TLS : global->function ? STT_FUNC : STT_OBJECT,
            .visibility = global->protected_definition ? STV_PROTECTED : STV_DEFAULT
        };
        if (!imported) {
            entry.value = global->is_tls ? (uint64_t)global->tls_offset + tls_block_size(layout) :
                                           vaddr_of(layout, global->address);
            if (global->kind == GSYM_COMMON || global->kind == GSYM_COPY) {
                entry.size = global->storage_size;
                if (layout->shared) entry.section = (uint16_t)(layout->common_section + 1);
            } else if (!global->synthetic) {
                const LinkObject *object = &linker->objects.data[global->object_index];
                const ObjSymbol *definition = &object->object.symbols.data[global->symbol_index];
                entry.size = definition->size;
                if (definition->section == OBJ_ABS) {
                    entry.section = SHN_ABS;
                    entry.value = global->address;
                } else if (layout->shared) {
                    uint32_t section_index = object->section_output[definition->section];
                    if (global->is_tls)
                        section_index = object->object.sections.data[definition->section].flags & OBJ_SECTION_NOBITS ?
                                        layout->sections.length : layout->tls_section;
                    entry.section = (uint16_t)(section_index + 1);
                }
            }
        }
        size_t offset = (size_t)global->dynamic_index * elf_symbol_size(layout->elf32);
        elf_write_symbol(symbols->data + offset, &entry, layout->elf32);
    }
}

static const char *fill_dynamic_plt(Layout *layout) {
    const Linker *linker = layout->linker;
    const OutSection *got = &layout->sections.data[layout->got_section];
    OutSection *plt = &layout->sections.data[layout->plt_section];
    Buffer *relocations = layout->plt_reloc_section == LINK_NO_SLOT ? NULL :
                          &layout->sections.data[layout->plt_reloc_section].bytes;
    uint32_t index;
    for (index = 0; index < layout->plt.length; index++) {
        const PltStub *stub = &layout->plt.data[index];
        const GlobalSymbol *global = reference_global(linker, stub);
        uint64_t got_address = got->vaddr + (uint64_t)global->slots[GOT_ADDRESS] * word_size(layout);
        const char *error = write_plt_jump(layout, plt, index, got_address);
        if (error) return error;
        if (relocations) {
            DynamicRelocation relocation = {vaddr_of(layout, got_address), 0, global->dynamic_index,
                                            layout->runtime->jump_slot, false};
            write_dynamic_relocation(layout, relocations, index, &relocation);
        }
    }
    return NULL;
}

static const char *fill_dynamic_content(Layout *layout) {
    const Linker *linker = layout->linker;
    Buffer *dynamic = &layout->sections.data[layout->dynamic_section].bytes;
    unsigned rel_tag = layout->elf32 ? DT_REL : DT_RELA;
    uint32_t index;
    size_t tag = 0;
    fill_dynamic_symbols(layout);
    if (layout->plt_section != LINK_NO_SLOT) {
        const char *error = fill_dynamic_plt(layout);
        if (error) return error;
    }
    for (index = 0; index < layout->dynamic_symbols.length; index++) {
        uint32_t global_index = layout->dynamic_symbols.data[index].global_index;
        const GlobalSymbol *global = &linker->globals.data[global_index];
        if (global->kind == GSYM_COPY && global->copy_leader == global_index)
            record_dynamic_relocation(layout, global->address, global->dynamic_index, layout->runtime->copy, 0);
    }

    for (index = 0; index < linker->shared_libraries.length; index++)
        write_dyn_tag(layout, dynamic, tag++, DT_NEEDED, layout->needed_name_offsets.data[index]);
    write_dyn_tag(layout, dynamic, tag++, DT_HASH, vaddr_of(layout, layout->sections.data[layout->hash_section].vaddr));
    write_dyn_tag(layout, dynamic, tag++, DT_STRTAB, vaddr_of(layout, layout->sections.data[layout->dynstr_section].vaddr));
    write_dyn_tag(layout, dynamic, tag++, DT_SYMTAB, vaddr_of(layout, layout->sections.data[layout->dynsym_section].vaddr));
    write_dyn_tag(layout, dynamic, tag++, DT_STRSZ, layout->sections.data[layout->dynstr_section].bytes.length);
    write_dyn_tag(layout, dynamic, tag++, DT_SYMENT, elf_symbol_size(layout->elf32));
    for (index = 0; index < sizeof startup_sections / sizeof *startup_sections; index++) {
        const OutSection *section = find_section(layout, startup_sections[index].name);
        if (!section || !section->bytes.length) continue;
        write_dyn_tag(layout, dynamic, tag++, startup_sections[index].address_tag, vaddr_of(layout, section->vaddr));
        if (startup_sections[index].size_tag)
            write_dyn_tag(layout, dynamic, tag++, startup_sections[index].size_tag, section->bytes.length);
    }
    if (layout->plt_reloc_section != LINK_NO_SLOT) {
        const OutSection *got = &layout->sections.data[layout->got_section];
        const OutSection *relocations = &layout->sections.data[layout->plt_reloc_section];
        write_dyn_tag(layout, dynamic, tag++, DT_PLTGOT, vaddr_of(layout, got->vaddr));
        write_dyn_tag(layout, dynamic, tag++, DT_PLTRELSZ, relocations->bytes.length);
        write_dyn_tag(layout, dynamic, tag++, DT_PLTREL, rel_tag);
        write_dyn_tag(layout, dynamic, tag++, DT_JMPREL, vaddr_of(layout, relocations->vaddr));
    }
    if (layout->dynamic_relocations.length) {
        OutSection *relocations = &layout->sections.data[layout->dyn_reloc_section];
        size_t entry = 0;
        unsigned pass;
        /* Resolvers can read data and call PLT entries from their image. */
        for (pass = 0; pass < 2; pass++) {
            for (index = 0; index < layout->dynamic_relocations.length; index++) {
                const DynamicRelocation *relocation = &layout->dynamic_relocations.data[index];
                if (relocation->ifunc == (pass == 1))
                    write_dynamic_relocation(layout, &relocations->bytes, entry++, relocation);
            }
        }
        write_dyn_tag(layout, dynamic, tag++, rel_tag, vaddr_of(layout, relocations->vaddr));
        write_dyn_tag(layout, dynamic, tag++, layout->elf32 ? DT_RELSZ : DT_RELASZ,
                      (uint64_t)layout->dynamic_relocations.length * elf_reloc_size(layout->elf32));
        write_dyn_tag(layout, dynamic, tag++, layout->elf32 ? DT_RELENT : DT_RELAENT, elf_reloc_size(layout->elf32));
    }
    write_dyn_tag(layout, dynamic, tag++, DT_FLAGS,
                  DF_BIND_NOW | (layout->shared && layout->runtime_static_tls ? DF_STATIC_TLS : 0));
    write_dyn_tag(layout, dynamic, tag++, DT_FLAGS_1, DF_1_NOW);
    if (uses_bsd_startup(layout)) {
        OutSection *got = &layout->sections.data[layout->got_section];
        write_word(layout, &got->bytes, 0, vaddr_of(layout, layout->sections.data[layout->dynamic_section].vaddr));
        write_dyn_tag(layout, dynamic, tag++, DT_BIND_NOW, 0);
    }
    write_dyn_tag(layout, dynamic, tag, DT_NULL, 0);
    return NULL;
}

typedef struct {
    const ObjSection *section;
    OutSection *out;
    const ObjReloc *reloc;
    size_t at;
    uint64_t place;
    bool in_tls;
} Patch;

static uint64_t plt_address(const Layout *layout, const GlobalSymbol *global) {
    return layout->sections.data[layout->plt_section].vaddr + (uint64_t)global->dyn_plt_stub * plt_entry_size(layout);
}

static const char *apply_absolute(Layout *layout, const Patch *patch, const Resolved *symbol) {
    const ObjReloc *reloc = patch->reloc;
    Buffer *dest = &patch->out->bytes;
    size_t at = patch->at;
    uint64_t address = symbol->address;
    bool ifunc = symbol->ifunc;
    uint64_t addend = (uint64_t)reloc->addend;
    uint64_t value;
    if (ifunc && !patch->in_tls && !addend && canonical_ifunc(layout, &symbol->ref)) {
        address = iplt_address(layout, &symbol->ref);
        ifunc = false;
    }
    value = (symbol->tls ? (uint64_t)symbol->tls_offset : address) + addend;
    if (layout->machine == ELF_MACHINE_ARM64 && (symbol->bind || symbol->relative || ifunc) && (patch->place & 7))
        return "an AArch64 runtime pointer must be eight-byte aligned";
    if (ifunc) {
        if (addend || patch->in_tls || !(patch->out->flags & OBJ_SECTION_WRITE) ||
            reloc->kind != (layout->elf32 ? OBJ_REL_ABS32 : OBJ_REL_ABS64)) {
            const LinkObject *input = &layout->linker->objects.data[symbol->ref.object_index];
            return arena_printf(layout->linker->arena, "unsupported IFUNC pointer to %s in %s(%s), kind %u, addend %lld",
                                input->object.symbols.data[reloc->symbol].name, input->name, patch->section->name,
                                (unsigned)reloc->kind, (long long)reloc->addend);
        }
        relocate_ifunc(layout, &symbol->ref, dest, at, patch->place, address, layout->runtime->absolute);
        return NULL;
    }
    if (!layout->elf32 && reloc->kind != OBJ_REL_ABS64) {
        if (symbol->bind || symbol->relative) return "a 32-bit absolute ELF64 relocation requires a fixed address";
        if (reloc->kind == OBJ_REL_ABS32_SIGNED) {
            if (!fits_signed_field(value, 32))
                return "a signed absolute ELF64 relocation exceeds 32 bits";
        } else if (value > UINT32_MAX) {
            return "an unsigned absolute ELF64 relocation exceeds 32 bits";
        }
        write_u32_at(dest, at, (uint32_t)value);
        return NULL;
    }
    if ((symbol->bind || symbol->relative) && !(patch->out->flags & OBJ_SECTION_WRITE))
        return "a runtime ELF pointer relocation requires writable image data";
    if (symbol->bind) {
        uint32_t index = symbol->global->dynamic_index;
        record_dynamic_relocation(layout, patch->place, index, layout->runtime->absolute, addend);
        value = addend;
    } else if (symbol->relative) {
        value -= LOAD_BASE;
        record_dynamic_relocation(layout, patch->place, 0, layout->runtime->relative, value);
    }
    write_word(layout, dest, at, value);
    return NULL;
}

static const char *apply_x86(Layout *layout, const Patch *patch, const Resolved *symbol) {
    const ObjReloc *reloc = patch->reloc;
    Buffer *dest = &patch->out->bytes;
    uint8_t kind = reloc->kind;
    uint64_t addend = (uint64_t)reloc->addend;
    uint64_t value;
    bool wide = false;
    switch (kind) {
    case OBJ_REL_PC32: case OBJ_REL_PC64:
    case OBJ_REL_PLT32: case OBJ_REL_PLTOFF64: {
        uint64_t base = kind == OBJ_REL_PLTOFF64 ? layout->sections.data[layout->got_section].vaddr : patch->place;
        if (symbol->dynamic && (kind == OBJ_REL_PC32 || kind == OBJ_REL_PC64))
            return "a direct (non-PLT/GOT) reference to a dynamically-linked symbol is not supported";
        uint64_t target = symbol->ifunc ? iplt_address(layout, &symbol->ref) :
                          symbol->dynamic ? plt_address(layout, symbol->global) : symbol->address;
        value = target + addend - base;
        wide = kind == OBJ_REL_PC64 || kind == OBJ_REL_PLTOFF64;
        if (!wide && !layout->elf32 && !fits_signed_field(value, 32))
            return "x86-64 PC-relative displacement exceeds signed 32 bits";
        break;
    }
    case OBJ_REL_GOTOFF32: case OBJ_REL_GOTOFF64:
    case OBJ_REL_GOTPC32: case OBJ_REL_GOTPC64: {
        uint64_t got = layout->sections.data[layout->got_section].vaddr;
        bool from_got = kind == OBJ_REL_GOTOFF32 || kind == OBJ_REL_GOTOFF64;
        if (from_got && symbol->dynamic) return "a GOT-relative ELF relocation requires a definition in the output";
        value = (from_got ? symbol->address - got : got - patch->place) + addend;
        wide = kind == OBJ_REL_GOTOFF64 || kind == OBJ_REL_GOTPC64;
        if (kind == OBJ_REL_GOTPC32 && !layout->elf32 && !fits_signed_field(value, 32))
            return "x86-64 GOT base displacement exceeds signed 32 bits";
        break;
    }
    case OBJ_REL_DTPOFF32:
        if (!symbol->tls || symbol->dynamic)
            return "a module-relative TLS relocation requires a definition in the output";
        value = (uint64_t)symbol->tls_offset + tls_block_size(layout) + addend;
        if (!fits_signed_field(value, 32)) return "an ELF TLS module offset exceeds 32 bits";
        break;
    case OBJ_REL_TPOFF32: case OBJ_REL_NEGATED_TPOFF32:
        if (!symbol->tls || layout->shared || symbol->dynamic)
            return "a Local Exec TLS relocation requires a TLS definition in the executable";
        value = (uint64_t)symbol->tls_offset;
        if (kind == OBJ_REL_NEGATED_TPOFF32) value = 0 - value;
        value += addend;
        break;
    default: {
        LinkSlot slot = relocation_slot(kind);
        if (slot == LINK_SLOT_COUNT) return "an unsupported relocation kind reached the linker core";
        value = (uint64_t)*reference_slot(layout->linker, &symbol->ref, slot) * word_size(layout) + addend;
        if (kind == OBJ_REL_GOT32 || kind == OBJ_REL_GOT64 || (slot != GOT_ADDRESS && !layout->elf32))
            value += layout->sections.data[layout->got_section].vaddr - patch->place;
        if (kind == OBJ_REL_GOTTPOFF_ABS32) {
            if (layout->shared) return "an absolute Initial Exec GOT reference requires an ELF executable";
            value += layout->sections.data[layout->got_section].vaddr;
        }
        if (kind == OBJ_REL_GOT32 && !fits_signed_field(value, 32))
            return "x86-64 GOT displacement exceeds signed 32 bits";
        if (kind == OBJ_REL_GOT_ENTRY32 && !layout->elf32 && value > UINT32_MAX)
            return "x86-64 GOT entry offset exceeds unsigned 32 bits";
        wide = kind == OBJ_REL_GOT64 || kind == OBJ_REL_GOT_ENTRY64;
        break;
    }
    }
    if (wide) write_u64_at(dest, patch->at, value);
    else write_u32_at(dest, patch->at, (uint32_t)value);
    return NULL;
}

/* AArch64 and RV64 use 8-byte GOT entries. Resolvers and external calls
 * target the local indirection stub instead of the symbol's raw address. */
static const char *instruction_address(Layout *layout, const ObjReloc *target, const Resolved *symbol,
                                       LinkSlot slot, uint64_t *address) {
    uint8_t kind = target->kind;
    bool arm64 = layout->machine == ELF_MACHINE_ARM64;
    bool call = arm64 ? kind == OBJ_REL_ARM64_CALL26 || kind == OBJ_REL_ARM64_JUMP26
                      : kind == OBJ_REL_RISCV_CALL || kind == OBJ_REL_RISCV_JAL;
    *address = symbol->address;
    if (slot != LINK_SLOT_COUNT) {
        uint32_t index = *reference_slot(layout->linker, &symbol->ref, slot);
        *address = layout->sections.data[layout->got_section].vaddr + (uint64_t)index * 8;
        return NULL;
    }
    if (symbol->ifunc) {
        if (arm64 && target->addend) return "an AArch64 IFUNC relocation requires a zero addend";
        if (arm64 && !call && kind != OBJ_REL_PC32)
            return "an AArch64 IFUNC needs a call, GOT entry or writable pointer";
        if (!arm64 && (!call || target->addend))
            return "a RISC-V IFUNC requires a GOT slot, writable pointer or direct call";
        *address = iplt_address(layout, &symbol->ref);
    }
    if (symbol->dynamic || (!symbol->ifunc && preemptible_definition(layout, symbol->global))) {
        if (!call || symbol->global->dyn_plt_stub == LINK_NO_SLOT || target->addend)
            return arm64 ? "an AArch64 runtime-bound symbol requires a GOT slot or a call with no addend"
                         : "a RISC-V runtime-bound symbol requires a GOT slot or a call with no addend";
        *address = plt_address(layout, symbol->global);
    }
    return NULL;
}

static const char *apply_arm64(Layout *layout, const Patch *patch, const Resolved *symbol) {
    const ObjReloc *reloc = patch->reloc;
    uint8_t kind = reloc->kind;
    LinkSlot slot = relocation_slot(kind);
    bool got = slot != LINK_SLOT_COUNT;
    bool tls = needs_tls_symbol(kind);
    bool narrow = kind == OBJ_REL_ABS32 || kind == OBJ_REL_ARM64_ABS16;
    uint64_t address;
    if (tls && !symbol->tls && !(got && slot != GOT_ADDRESS && symbol->weak))
        return "an AArch64 TLS relocation needs a TLS symbol";
    if (slot == GOT_TLSDESC && reloc->addend)
        return "an AArch64 TLS descriptor relocation needs a zero addend";
    if (layout->shared && tls && !got) return "AArch64 Local Exec TLS requires an executable";
    if (narrow && symbol->relative) return "an AArch64 narrow absolute relocation requires a fixed address";
    if (patch->in_tls && !narrow) return "unsupported AArch64 relocation inside a TLS template";
    const char *error = instruction_address(layout, reloc, symbol, slot, &address);
    if (error) return error;
    if (!got) {
        if (tls) address = arm64_tprel(layout, symbol->tls_offset);
        address += (uint64_t)reloc->addend;
    }
    return link_arm64_relocate(&patch->out->bytes, patch->at, reloc, address, patch->place, symbol->weak && !got);
}

static const char *apply_uleb_pair(const Patch *patch, const Resolved *symbol, uint32_t index, uint64_t *base) {
    const ObjReloc *reloc = patch->reloc;
    const ObjSection *section = patch->section;
    bool set = reloc->kind == OBJ_REL_RISCV_SET_ULEB128;
    uint32_t other = set ? index + 1 : index - 1;
    uint8_t expected = set ? OBJ_REL_RISCV_SUB_ULEB128 : OBJ_REL_RISCV_SET_ULEB128;
    if (other >= section->relocs.length || section->relocs.data[other].kind != expected ||
        section->relocs.data[other].offset != reloc->offset)
        return "unpaired RISC-V ULEB128 relocation";
    if (symbol->dynamic || symbol->ifunc || symbol->tls || patch->in_tls)
        return "a RISC-V ULEB128 relocation requires a fixed address";
    uint64_t value = symbol->address + (uint64_t)reloc->addend;
    if (set) {
        *base = value;
        return NULL;
    }
    if (value > *base) return "a RISC-V ULEB128 relocation has a negative value";
    return riscv64_apply_uleb128(patch->out->bytes.data + patch->at, section->data.length - reloc->offset,
                                *base - value);
}

static const char *apply_riscv64(Layout *layout, const Patch *patch, const Resolved *symbol,
                                 const ObjReloc *target, uint64_t relative_base) {
    uint8_t kind = target->kind;
    LinkSlot slot = relocation_slot(kind);
    bool got = slot != LINK_SLOT_COUNT;
    bool tls = needs_tls_symbol(kind);
    unsigned alignment = (layout->elf_flags & EF_RISCV_RVC) ? 2 : 4;
    uint64_t value;
    if ((symbol->tls && !tls) || (tls && !symbol->tls && !(got && symbol->weak)))
        return "RISC-V TLS relocation and symbol type do not match";
    if (symbol->relative && (kind == OBJ_REL_ABS32 || kind == OBJ_REL_RISCV_HI20 ||
        kind == OBJ_REL_RISCV_LO12_I || kind == OBJ_REL_RISCV_LO12_S))
        return "a RISC-V absolute relocation requires a fixed address";
    if (layout->shared && tls && !got) return "a RISC-V shared object requires a GOT-based TLS model";
    if (patch->in_tls && kind != OBJ_REL_ABS32) return "unsupported RISC-V relocation inside a TLS template";
    if (patch->reloc->kind >= OBJ_REL_RISCV_BRANCH && patch->reloc->kind <= OBJ_REL_RISCV_TPREL_LO12_S &&
        (patch->place % alignment || relative_base % alignment))
        return "misaligned RISC-V instruction relocation";
    const char *error = instruction_address(layout, target, symbol, slot, &value);
    if (error) return error;
    value += (uint64_t)target->addend;
    if (got) {
        if (target->addend) return "a RISC-V GOT high relocation needs a zero addend";
        value -= relative_base;
    } else if (tls) {
        value = (uint64_t)symbol->tls_offset + tls_block_size(layout) + (uint64_t)target->addend;
    } else if (kind == OBJ_REL_RISCV_PCREL_HI20 || kind == OBJ_REL_RISCV_CALL ||
               kind == OBJ_REL_PC32 || kind == OBJ_REL_RISCV_BRANCH || kind == OBJ_REL_RISCV_JAL ||
               kind == OBJ_REL_RISCV_RVC_BRANCH || kind == OBJ_REL_RISCV_RVC_JUMP) {
        value -= relative_base;
    }
    return riscv64_apply_relocation(patch->out->bytes.data + patch->at, patch->reloc->kind, value);
}

static const char *apply_section(Layout *layout, uint32_t object_index, uint32_t section_index) {
    Linker *linker = layout->linker;
    const LinkObject *input = &linker->objects.data[object_index];
    const ObjSection *section = &input->object.sections.data[section_index];
    bool in_tls = (section->flags & OBJ_SECTION_TLS) != 0;
    bool riscv64 = layout->machine == ELF_MACHINE_RISCV;
    bool arm64 = layout->machine == ELF_MACHINE_ARM64;
    OutSection *out = &layout->sections.data[in_tls ? layout->tls_section : input->section_output[section_index]];
    /* TLS addresses are already offsets into the initialized template. */
    uint64_t base = input->section_address[section_index] - (in_tls ? 0 : out->vaddr);
    uint64_t uleb_base = 0;
    Map high_relocations = {0};

    /* The low half names the position of its high instruction, which may
     * occur anywhere in the section's relocation list. */
    if (riscv64) {
        for (uint32_t index = 0; index < section->relocs.length; index++) {
            const ObjReloc *reloc = &section->relocs.data[index];
            if (reloc->kind < OBJ_REL_RISCV_PCREL_HI20 || reloc->kind > OBJ_REL_RISCV_TLS_GD_HI20) continue;
            const char *key = (const char *)&reloc->offset;
            if (map_get(&high_relocations, key, sizeof reloc->offset))
                return "more than one RISC-V high relocation at the same offset";
            map_put(linker->arena, &high_relocations, key, sizeof reloc->offset, index + 1);
        }
    }
    for (uint32_t index = 0; index < section->relocs.length; index++) {
        const ObjReloc *reloc = &section->relocs.data[index];
        const ObjReloc *target = reloc;
        uint8_t kind = reloc->kind;
        size_t at = (size_t)(base + reloc->offset);
        Patch patch = {section, out, reloc, at, out->vaddr + at, in_tls};
        uint64_t relative_base = patch.place;
        if (riscv64 && (kind == OBJ_REL_RISCV_PCREL_LO12_I || kind == OBJ_REL_RISCV_PCREL_LO12_S)) {
            const ObjSymbol *anchor = &input->object.symbols.data[reloc->symbol];
            if (reloc->addend || anchor->section != section_index || anchor->offset > UINT32_MAX)
                return "invalid RISC-V PCREL_LO12 anchor";
            uint32_t offset = (uint32_t)anchor->offset;
            uint32_t found = map_get(&high_relocations, (const char *)&offset, sizeof offset);
            if (!found) return "RISC-V PCREL_LO12 has no matching high relocation";
            target = &section->relocs.data[found - 1];
            relative_base = out->vaddr + base + offset;
        }
        if (kind == OBJ_REL_TLSLD || kind == OBJ_REL_TLSLD32) {
            if (in_tls) return "a Local Dynamic TLS instruction relocation is inside the TLS template";
            uint64_t value = (uint64_t)layout->tls_module_slot * word_size(layout);
            if (!layout->elf32) value += layout->sections.data[layout->got_section].vaddr - patch.place;
            write_u32_at(&out->bytes, at, (uint32_t)(value + (uint64_t)reloc->addend));
            continue;
        }
        Reference ref = {.object_index = object_index, .symbol_index = target->symbol};
        Resolved symbol = resolve_reference(layout, ref);
        const char *error;
        if (arm64 && symbol.tls && !needs_tls_symbol(kind))
            return "an AArch64 TLS symbol needs a TLS relocation";
        if (riscv64 && kind == OBJ_REL_ABS64 && symbol.tls)
            return "RISC-V TLS relocation and symbol type do not match";
        if (riscv64 && (kind == OBJ_REL_RISCV_SET_ULEB128 || kind == OBJ_REL_RISCV_SUB_ULEB128))
            error = apply_uleb_pair(&patch, &symbol, index, &uleb_base);
        else if (riscv64 && kind != OBJ_REL_ABS64)
            error = apply_riscv64(layout, &patch, &symbol, target, relative_base);
        else if (arm64 && kind != OBJ_REL_ABS64)
            error = apply_arm64(layout, &patch, &symbol);
        else {
            if ((layout->shared || symbol.dynamic) && symbol.tls && !needs_tls_symbol(kind))
                return "a dynamic ELF TLS symbol requires a TLS relocation";
            if (kind == OBJ_REL_ABS64 || kind == OBJ_REL_ABS32 || kind == OBJ_REL_ABS32_SIGNED)
                error = apply_absolute(layout, &patch, &symbol);
            else if (in_tls && kind != OBJ_REL_TPOFF32)
                return "an unsupported relocation kind inside a TLS section reached the linker core";
            else
                error = apply_x86(layout, &patch, &symbol);
        }
        if (error) return error;
    }
    return NULL;
}

static const char *apply_relocations(Layout *layout) {
    for (uint32_t index = 0; index < layout->linker->objects.length; index++) {
        const Object *object = &layout->linker->objects.data[index].object;
        for (uint32_t part = 0; part < object->sections.length; part++) {
            const ObjSection *section = &object->sections.data[part];
            if (!section->relocs.length || (section->flags & OBJ_SECTION_DISCARDED)) continue;
            const char *error = apply_section(layout, index, part);
            if (error) return error;
        }
    }
    return NULL;
}

static void write_phdr(const Layout *layout, Buffer *image, size_t *offset, uint32_t type, uint32_t flags,
                       uint64_t file_offset, uint64_t vaddr, uint64_t filesz, uint64_t memsz, uint64_t align) {
    uint8_t *p = (uint8_t *)image->data + *offset;
    put_u32(p, type);
    if (layout->elf32) {
        put_u32(p + 4, (uint32_t)file_offset);
        put_u32(p + 8, (uint32_t)vaddr);
        put_u32(p + 12, (uint32_t)vaddr);
        put_u32(p + 16, (uint32_t)filesz);
        put_u32(p + 20, (uint32_t)memsz);
        put_u32(p + 24, flags);
        put_u32(p + 28, (uint32_t)align);
    } else {
        put_u32(p + 4, flags);
        put_u64(p + 8, file_offset);
        put_u64(p + 16, vaddr);
        put_u64(p + 24, vaddr);
        put_u64(p + 32, filesz);
        put_u64(p + 40, memsz);
        put_u64(p + 48, align);
    }
    *offset += elf_program_header_size(layout->elf32);
}

static void write_image_header(const Layout *layout, Buffer *image, uint64_t entry) {
    ElfOsAbi osabi = layout->osabi;
    unsigned size = elf_header_size(layout->elf32);
    if (layout->has_ifunc && osabi == ELF_OSABI_SYSTEM_V) osabi = ELF_OSABI_GNU;
    elf_write_header(image->data, layout->machine, osabi, layout->shared ? ET_DYN : ET_EXEC, layout->elf_flags);
    write_word(layout, image, 24, entry);
    write_word(layout, image, 24 + word_size(layout), size);
    put_u16(image->data + size - 10, (uint16_t)elf_program_header_size(layout->elf32));
    put_u16(image->data + size - 8, (uint16_t)program_header_count(layout, layout->data_memsz != 0));
}

static void append_named_section(Buffer *headers, Buffer *names, ElfSectionHeader *section,
                                 const char *name, bool elf32) {
    section->name = strings_add(names, name);
    elf_write_section_header(buffer_extend(headers, elf_section_header_size(elf32)), section, elf32);
}

/* The loader uses program headers. Static linkers also need the section
 * table to consume the shared object's symbols. Keep it outside PT_LOAD. */
static const char *append_shared_section_table(const Layout *layout, Buffer *image) {
    Buffer headers = {0}, names = {0};
    ElfSectionHeader names_header = { .type = SHT_STRTAB, .offset = image->length, .alignment = 1 };
    unsigned width = word_size(layout), header_size = elf_section_header_size(layout->elf32);
    uint32_t index, count = layout->sections.length + (layout->tbss_size != 0) + 2;
    uint64_t table_offset;
    const char *error = NULL;

    if (count >= SHN_LORESERVE) return "too many sections in the ELF shared object";
    buffer_zero(&headers, header_size);
    buffer_zero(&names, 1);
    for (index = 0; index < layout->sections.length; index++) {
        const OutSection *out = &layout->sections.data[index];
        const char *name = out->name;
        ElfSectionHeader section = {
            .type = out->nobits ? SHT_NOBITS : SHT_PROGBITS, .flags = SHF_ALLOC,
            .address = vaddr_of(layout, out->vaddr), .offset = out->vaddr - LOAD_BASE,
            .size = out->nobits ? out->nobits_size : out->bytes.length, .alignment = out->align
        };
        if (out->flags & OBJ_SECTION_WRITE) section.flags |= SHF_WRITE;
        if (out->flags & OBJ_SECTION_EXEC) section.flags |= SHF_EXECINSTR;
        if (index == layout->dynsym_section) {
            section.type = SHT_DYNSYM;
            section.link = layout->dynstr_section + 1;
            section.info = 1; /* Only the null symbol is local. */
            section.entry_size = elf_symbol_size(layout->elf32);
        } else if (index == layout->dynstr_section) {
            section.type = SHT_STRTAB;
        } else if (index == layout->hash_section) {
            section.type = SHT_HASH;
            section.link = layout->dynsym_section + 1;
            section.entry_size = 4;
        } else if (index == layout->dynamic_section) {
            section.type = SHT_DYNAMIC;
            section.link = layout->dynstr_section + 1;
            section.entry_size = 2 * width;
        } else if (index == layout->dyn_reloc_section || index == layout->plt_reloc_section) {
            section.type = layout->elf32 ? SHT_REL : SHT_RELA;
            section.link = layout->dynsym_section + 1;
            section.entry_size = elf_reloc_size(layout->elf32);
            if (index == layout->dyn_reloc_section) {
                section.size = layout->dynamic_relocations.length * section.entry_size;
            } else {
                section.info = layout->got_section + 1;
                section.flags |= SHF_INFO_LINK;
            }
        } else if (layout->has_tls && index == layout->tls_section) {
            section.flags |= SHF_TLS;
        } else {
            unsigned array;
            for (array = 0; array < INIT_ARRAY_COUNT; array++) {
                if (strcmp(name, startup_sections[array].name)) continue;
                section.type = startup_sections[array].section_type;
                section.entry_size = width;
                break;
            }
        }
        append_named_section(&headers, &names, &section, name, layout->elf32);
    }
    if (layout->tbss_size) {
        uint64_t first_zero = layout->sections.data[layout->tls_section].vaddr + layout->tdata_size;
        ElfSectionHeader section = { .type = SHT_NOBITS, .flags = SHF_ALLOC | SHF_WRITE | SHF_TLS,
            .address = vaddr_of(layout, first_zero), .offset = first_zero - LOAD_BASE,
            .size = layout->tbss_size, .alignment = 1 };
        append_named_section(&headers, &names, &section, ".tbss", layout->elf32);
    }
    names_header.size = names.length + sizeof ".shstrtab";
    append_named_section(&headers, &names, &names_header, ".shstrtab", layout->elf32);
    table_offset = round_up((uint64_t)image->length + names.length, width);
    if (layout->elf32 && table_offset + headers.length > UINT32_MAX) {
        error = "ELF32 section headers exceed the file offset range";
    } else {
        buffer_put(image, names.data, names.length);
        buffer_zero(image, (size_t)(table_offset - image->length));
        elf_set_sections(image, layout->elf32, (uint16_t)count);
        buffer_put(image, headers.data, headers.length);
    }
    free(headers.data);
    free(names.data);
    return error;
}

static const char *serialize_elf(Layout *layout, const char *entry_symbol, char **output, size_t *output_length) {
    Linker *linker = layout->linker;
    Buffer image = {0};
    GlobalSymbol *entry = entry_symbol ? linker_lookup(linker, entry_symbol) : NULL;
    uint32_t index;
    size_t phdr_offset;

    if (layout->elf32) {
        uint64_t data_address = vaddr_of(layout, layout->data_vaddr);
        if (data_address > UINT32_MAX || layout->data_memsz > UINT32_MAX - data_address ||
            (entry && entry->address > UINT32_MAX))
            return "ELF32 image exceeds the 32-bit address range";
    }

    buffer_zero(&image, (size_t)layout->header_size); /* ehdr+phdrs: patched in below, once addresses are final */

    for (index = 0; index < layout->sections.length; index++) {
        OutSection *section = &layout->sections.data[index];
        if (section->flags & OBJ_SECTION_WRITE) continue;
        if (section->vaddr - LOAD_BASE > image.length) buffer_zero(&image, (size_t)(section->vaddr - LOAD_BASE - image.length));
        if (!section->nobits) buffer_put(&image, section->bytes.data, section->bytes.length);
    }
    if (layout->data_memsz && layout->data_vaddr - LOAD_BASE > image.length)
        buffer_zero(&image, (size_t)(layout->data_vaddr - LOAD_BASE - image.length));
    for (index = 0; index < layout->sections.length; index++) {
        OutSection *section = &layout->sections.data[index];
        if (!(section->flags & OBJ_SECTION_WRITE) || section->nobits || !section->bytes.length) continue;
        if (section->vaddr - LOAD_BASE > image.length) buffer_zero(&image, (size_t)(section->vaddr - LOAD_BASE - image.length));
        buffer_put(&image, section->bytes.data, section->bytes.length);
    }
    /* NOBITS (.bss-like) sections contribute no file bytes: the image ends at data_filesz */

    write_image_header(layout, &image, entry ? entry->address : 0);
    phdr_offset = elf_header_size(layout->elf32);
    if (program_header_mapping(layout)) {
        uint64_t size = (uint64_t)program_header_count(layout, layout->data_memsz != 0) *
                        elf_program_header_size(layout->elf32);
        write_phdr(layout, &image, &phdr_offset, PT_PHDR, 4, phdr_offset,
                   LOAD_BASE + phdr_offset, size, size, word_size(layout));
    }
    if (layout->interp_section != LINK_NO_SLOT) {
        OutSection *interp = &layout->sections.data[layout->interp_section];
        write_phdr(layout, &image, &phdr_offset, PT_INTERP, 4 /* R */, interp->vaddr - LOAD_BASE,
                   vaddr_of(layout, interp->vaddr), interp->bytes.length, interp->bytes.length, 1);
    }
    write_phdr(layout, &image, &phdr_offset, PT_LOAD, 5 /* R+X */, 0, vaddr_of(layout, LOAD_BASE),
               layout->text_vaddr + layout->text_size - LOAD_BASE, layout->text_vaddr + layout->text_size - LOAD_BASE,
               segment_alignment(layout));
    /* OpenBSD rejects a PT_LOAD with zero p_memsz. */
    if (layout->data_memsz)
        write_phdr(layout, &image, &phdr_offset, PT_LOAD, 6 /* R+W */, layout->data_vaddr - LOAD_BASE,
                   vaddr_of(layout, layout->data_vaddr), layout->data_filesz, layout->data_memsz,
                   segment_alignment(layout));
    if (layout->has_tls) {
        OutSection *tls = &layout->sections.data[layout->tls_section];
        write_phdr(layout, &image, &phdr_offset, PT_TLS, 4 /* R */, tls->vaddr - LOAD_BASE,
                   vaddr_of(layout, tls->vaddr), layout->tdata_size, layout->tdata_size + layout->tbss_size,
                   layout->tls_align ? layout->tls_align : 1);
    }
    if (layout->shared || layout->dynamic_linked) {
        OutSection *dynamic = &layout->sections.data[layout->dynamic_section];
        write_phdr(layout, &image, &phdr_offset, PT_DYNAMIC, 6 /* R+W */,
                   dynamic->vaddr - LOAD_BASE, vaddr_of(layout, dynamic->vaddr),
                   dynamic->bytes.length, dynamic->bytes.length, word_size(layout));
    }
    for (index = 0; index < layout->bsd_segment_count; index++) {
        const BsdSegment *segment = &layout->bsd_segments[index];
        const OutSection *section = &layout->sections.data[segment->section];
        write_phdr(layout, &image, &phdr_offset, segment->type, segment->flags, section->vaddr - LOAD_BASE,
                   vaddr_of(layout, section->vaddr), section->bytes.length,
                   section->nobits ? section->nobits_size : section->bytes.length, section->align);
    }
    write_phdr(layout, &image, &phdr_offset, PT_GNU_STACK, layout->executable_stack ? 7 : 6,
               0, 0, 0, 0, 16);

    if (layout->shared) {
        const char *error = append_shared_section_table(layout, &image);
        if (error) {
            free(image.data);
            return error;
        }
    }
    *output = image.data;
    *output_length = image.length;
    return NULL;
}

/* Section buffers own their storage. The link arena owns all vectors. */
static void layout_free(Layout *layout) {
    uint32_t index;
    free(layout->tdata_bytes.data);
    for (index = 0; index < layout->sections.length; index++) free(layout->sections.data[index].bytes.data);
}

/* Export executable definitions needed by the selected shared libraries. */
static void mark_library_imports(Linker *linker) {
    uint32_t library_index;
    for (library_index = 0; library_index < linker->shared_libraries.length; library_index++) {
        const SharedLibrary *library = &linker->shared_libraries.data[library_index];
        uint32_t index;
        for (index = 0; index < library->imports.length; index++) {
            GlobalSymbol *global = linker_lookup(linker, library->imports.data[index]);
            if (global) global->imported_by_library = true;
        }
    }
}

const char *linker_layout(Linker *linker, const char *entry_symbol, char **output, size_t *output_length) {
    IrTarget target = linker->target;
    bool shared = !entry_symbol, riscv64 = target == IR_TARGET_RISCV64_LINUX;
    ElfMachine machine = elf_machine(target);
    Layout layout = {0};
    uint32_t index;
    if (entry_symbol && !*entry_symbol) return "an ELF executable needs an entry symbol";
    if (linker->error) return linker->error;
    layout.linker = linker;
    layout.shared = shared;
    layout.elf32 = machine == ELF_MACHINE_386;
    layout.machine = machine;
    layout.osabi = elf_osabi(target);
    layout.runtime = runtime_relocations(machine);
    layout.got_section = layout.iplt_section = layout.iplt_reloc_section = layout.common_section = LINK_NO_SLOT;
    layout.tls_module_slot = LINK_NO_SLOT;
    layout.dynsym_section = layout.dynstr_section = layout.hash_section = layout.dynamic_section =
        layout.dyn_reloc_section = LINK_NO_SLOT;
    layout.interp_section = layout.plt_section = layout.plt_reloc_section = LINK_NO_SLOT;

    for (index = 0; index < linker->shared_libraries.length; index++)
        if (linker->shared_libraries.data[index].elf_machine != (uint16_t)machine)
            return "shared library and ELF output have different architectures";
    const char *error = linker_resolve_image(linker, entry_symbol);
    if (error) return error;
    if (riscv64)
        for (index = 0; index < linker->objects.length; index++)
            layout.elf_flags |= linker->objects.data[index].object.elf_flags;

    layout.dynamic_linked = linker->shared_libraries.length != 0;
    if (!shared) mark_library_imports(linker);
    if (shared || layout.dynamic_linked) {
        /* Reserve the words used by the target loader at DT_PLTGOT. */
        unsigned reserved_words = riscv64 ? 2 : uses_bsd_startup(&layout) ? 3 : 0;
        GotSlot reserved = {.got_kind = GOT_RESERVED};
        for (index = 0; index < reserved_words; index++) append_got_slot(&layout, reserved);
    }
    merge_sections(&layout);
    if (uses_bsd_startup(&layout)) add_bsd_segments(&layout);
    if (!linker->error) linker->error = discover_got_iplt(&layout);
    if (!linker->error) prepare_iplt_slots(&layout);
    if (!linker->error) linker_select_copy_aliases(linker);
    if (!linker->error) prepare_global_storage(&layout);
    if (!linker->error) size_synthetic_sections(&layout);
    if (!linker->error && (shared || layout.dynamic_linked)) size_dynamic_sections(&layout);
    if (!linker->error) {
        assign_addresses(&layout);
        inject_synthetic_globals(&layout);
        finalize_section_addresses(&layout);
        resolve_global_addresses(&layout);
    }
    if (!linker->error) linker->error = fill_synthetic_content(&layout);
    if (!linker->error) linker->error = apply_relocations(&layout);
    if (!linker->error && (shared || layout.dynamic_linked)) linker->error = fill_dynamic_content(&layout);
    if (!linker->error) linker->error = serialize_elf(&layout, entry_symbol, output, output_length);
    layout_free(&layout);
    return linker->error;
}
