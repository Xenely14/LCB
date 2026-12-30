/* Relocatable sections, symbols and fixups shared by ELF, COFF and Mach-O. */
#ifndef OBJECT_H
#define OBJECT_H

#include <string.h>

#include "codegen/mir.h"

/* How a relocation's field is resolved. The
 * first six reuse mir.h's MIR_DIRECT..MIR_SECREL ordinals directly (an
 * instruction's own relocation kind, read off its MirOperand, needs no
 * translation); OBJ_REL_ABS64 is for a data initializer's "address of a
 * symbol", which never goes through an instruction at all. */
enum {
    OBJ_REL_PC32 = MIR_DIRECT,    /* S - P, e.g. a rip-relative lea */
    OBJ_REL_PLT32 = MIR_PLT,      /* S - P, a branch that may use a linkage stub */
    OBJ_REL_GOT32 = MIR_GOT,      /* S - P, a GOT entry's own address */
    OBJ_REL_TPOFF32 = MIR_TPOFF,  /* S, a local-exec TLS offset (ELF only) */
    OBJ_REL_GOTTPOFF = MIR_GOTTPOFF, /* S - P, an initial-exec TLS GOT slot (ELF only) */
    OBJ_REL_SECREL32 = MIR_SECREL,   /* S - section start (Windows TLS only) */
    OBJ_REL_ABS64,                    /* S, a full 64-bit address (data initializers) */
    OBJ_REL_ADDR32NB,                 /* S, a 32-bit RVA with no image base (Windows .pdata only) */
    OBJ_REL_ABS32,                    /* S, a 32-bit address */
    OBJ_REL_GOT_ENTRY32,              /* GOT entry offset from the GOT base */
    OBJ_REL_GOTPC32,                  /* GOT base minus the relocation place */
    OBJ_REL_GOTOFF32,                 /* symbol address minus the GOT base */
    OBJ_REL_TLSGD32,                  /* general-dynamic TLS descriptor offset from the GOT base */
    OBJ_REL_TLV32,                    /* S - P, a Darwin TLV descriptor GOT entry */
    OBJ_REL_TLSGD,                    /* S - P, an ELF64 TLS index pair in the GOT */
    OBJ_REL_TLSLD,                    /* S - P, the current module's ELF64 TLS index pair */
    OBJ_REL_DTPOFF32,                 /* S, an offset within the module's ELF TLS block */
    OBJ_REL_TLSLD32,                 /* The current module's ELF32 TLS index pair, relative to the GOT */
    OBJ_REL_GOTTPOFF_ABS32,          /* Address of an i386 Initial Exec GOT entry */
    OBJ_REL_GOT_NEGATED_TPOFF,       /* GOT-relative entry holding the negated i386 TLS offset */
    OBJ_REL_NEGATED_TPOFF32,         /* Negated Local Exec TLS offset on i386 */
    OBJ_REL_TLSDESC,                 /* TLS descriptor address on x86-64, GOT offset on i386 */
    OBJ_REL_ABS32_SIGNED,            /* S, an address sign-extended from a 32-bit field */
    OBJ_REL_ARM64_PREL64, OBJ_REL_ARM64_PREL16, OBJ_REL_ARM64_ABS16,
    OBJ_REL_ARM64_ADR21, OBJ_REL_ARM64_ADRP, OBJ_REL_ARM64_ADRP_NC,
    OBJ_REL_ARM64_BRANCH14, OBJ_REL_ARM64_BRANCH19, OBJ_REL_ARM64_JUMP26, OBJ_REL_ARM64_CALL26,
    /* The access size for these low-page relocations is 1 << (kind - LO12). */
    OBJ_REL_ARM64_LO12, OBJ_REL_ARM64_LO12_16, OBJ_REL_ARM64_LO12_32,
    OBJ_REL_ARM64_LO12_64, OBJ_REL_ARM64_LO12_128,
    OBJ_REL_ARM64_GOT_PAGE, OBJ_REL_ARM64_GOT_LO12,
    OBJ_REL_ARM64_TLS_IE_PAGE, OBJ_REL_ARM64_TLS_IE_LO12, OBJ_REL_ARM64_TLS_IE_LITERAL,
    OBJ_REL_ARM64_TLS_LE_HI12, OBJ_REL_ARM64_TLS_LE_LO12, OBJ_REL_ARM64_TLS_LE_LO12_NC,
    OBJ_REL_ARM64_TLSDESC_LITERAL, OBJ_REL_ARM64_TLSDESC_ADR, OBJ_REL_ARM64_TLSDESC_PAGE,
    OBJ_REL_ARM64_TLSDESC_LOAD, OBJ_REL_ARM64_TLSDESC_ADD, OBJ_REL_ARM64_TLSDESC_CALL,
    OBJ_REL_RISCV_BRANCH, OBJ_REL_RISCV_JAL, OBJ_REL_RISCV_CALL,
    OBJ_REL_RISCV_RVC_BRANCH, OBJ_REL_RISCV_RVC_JUMP,
    OBJ_REL_RISCV_PCREL_HI20, OBJ_REL_RISCV_GOT_HI20, OBJ_REL_RISCV_TLS_GOT_HI20, OBJ_REL_RISCV_TLS_GD_HI20,
    OBJ_REL_RISCV_PCREL_LO12_I, OBJ_REL_RISCV_PCREL_LO12_S,
    OBJ_REL_RISCV_HI20, OBJ_REL_RISCV_LO12_I, OBJ_REL_RISCV_LO12_S,
    OBJ_REL_RISCV_TPREL_HI20, OBJ_REL_RISCV_TPREL_LO12_I, OBJ_REL_RISCV_TPREL_LO12_S,
    /* Each group is ordered by the log2 of the relocated data size. */
    OBJ_REL_RISCV_ADD8, OBJ_REL_RISCV_ADD16, OBJ_REL_RISCV_ADD32, OBJ_REL_RISCV_ADD64,
    OBJ_REL_RISCV_SUB8, OBJ_REL_RISCV_SUB16, OBJ_REL_RISCV_SUB32, OBJ_REL_RISCV_SUB64,
    OBJ_REL_RISCV_SUB6, OBJ_REL_RISCV_SET6, OBJ_REL_RISCV_SET8, OBJ_REL_RISCV_SET16, OBJ_REL_RISCV_SET32,
    OBJ_REL_RISCV_SET_ULEB128, OBJ_REL_RISCV_SUB_ULEB128,
    OBJ_REL_RISCV_ALIGN,      /* Input padding, consumed before section layout. */
    OBJ_REL_ARM64_TLV_PAGE, OBJ_REL_ARM64_TLV_LO12,
    /* x86-64 full-width displacements and GOT offsets. */
    OBJ_REL_PC64, OBJ_REL_GOTOFF64, OBJ_REL_GOT_ENTRY64, OBJ_REL_GOT64, OBJ_REL_GOTPC64, OBJ_REL_PLTOFF64
};

static inline unsigned riscv_reloc_width(uint8_t kind) {
    if (kind >= OBJ_REL_RISCV_ADD8 && kind <= OBJ_REL_RISCV_ADD64) return 1u << (kind - OBJ_REL_RISCV_ADD8);
    if (kind >= OBJ_REL_RISCV_SUB8 && kind <= OBJ_REL_RISCV_SUB64) return 1u << (kind - OBJ_REL_RISCV_SUB8);
    if (kind >= OBJ_REL_RISCV_SET8 && kind <= OBJ_REL_RISCV_SET32) return 1u << (kind - OBJ_REL_RISCV_SET8);
    if (kind == OBJ_REL_RISCV_SET6 || kind == OBJ_REL_RISCV_SUB6 ||
        kind == OBJ_REL_RISCV_SET_ULEB128 || kind == OBJ_REL_RISCV_SUB_ULEB128) return 1;
    if (kind == OBJ_REL_RISCV_CALL || kind == OBJ_REL_ABS64) return 8;
    if (kind == OBJ_REL_RISCV_RVC_BRANCH || kind == OBJ_REL_RISCV_RVC_JUMP) return 2;
    return 4;
}

static inline bool needs_tls_symbol(uint8_t kind) {
    switch (kind) {
    case OBJ_REL_TPOFF32:
    case OBJ_REL_NEGATED_TPOFF32:
    case OBJ_REL_GOTTPOFF:
    case OBJ_REL_GOTTPOFF_ABS32:
    case OBJ_REL_GOT_NEGATED_TPOFF:
    case OBJ_REL_TLSGD:
    case OBJ_REL_TLSGD32:
    case OBJ_REL_TLSDESC:
    case OBJ_REL_DTPOFF32:
    case OBJ_REL_ARM64_TLS_IE_PAGE:
    case OBJ_REL_ARM64_TLS_IE_LO12:
    case OBJ_REL_ARM64_TLS_IE_LITERAL:
    case OBJ_REL_ARM64_TLS_LE_HI12:
    case OBJ_REL_ARM64_TLS_LE_LO12:
    case OBJ_REL_ARM64_TLS_LE_LO12_NC:
    case OBJ_REL_ARM64_TLSDESC_LITERAL:
    case OBJ_REL_ARM64_TLSDESC_ADR:
    case OBJ_REL_ARM64_TLSDESC_PAGE:
    case OBJ_REL_ARM64_TLSDESC_LOAD:
    case OBJ_REL_ARM64_TLSDESC_ADD:
    case OBJ_REL_ARM64_TLSDESC_CALL:
    case OBJ_REL_RISCV_TLS_GOT_HI20:
    case OBJ_REL_RISCV_TLS_GD_HI20:
    case OBJ_REL_RISCV_TPREL_HI20:
    case OBJ_REL_RISCV_TPREL_LO12_I:
    case OBJ_REL_RISCV_TPREL_LO12_S:
        return true;
    default:
        return false;
    }
}

typedef struct {
    uint32_t offset;   /* byte offset of the field within its section */
    uint32_t symbol;   /* index into Object.symbols */
    uint8_t kind;
    int64_t addend;
} ObjReloc;

#define OBJ_SECTION_WRITE 1u
#define OBJ_SECTION_EXEC 2u
#define OBJ_SECTION_TLS 4u
#define OBJ_SECTION_NOBITS 8u /* .bss/.tbss: size only, no stored bytes */
#define OBJ_SECTION_TLV_DESCRIPTORS 16u /* Mach-O descriptor table, separate from the TLS template */
#define OBJ_SECTION_DISCARDED 32u /* a contribution superseded by another COMDAT */

enum { OBJ_COMDAT_ANY = 2, OBJ_COMDAT_SAME_SIZE = 3, OBJ_COMDAT_ASSOCIATIVE = 5 };

typedef struct {
    const char *key;
    uint32_t parent;
    uint8_t selection;
} ObjComdat;

typedef struct {
    const char *name;
    uint32_t flags;
    uint32_t align;
    Buffer data; /* empty and ignored when NOBITS; data.length is then unused */
    uint64_t nobits_size;
    VECTOR(ObjReloc) relocs;
    ObjComdat *comdat;
    uint8_t macho_type;
} ObjSection;

#define OBJ_SYMBOL_GLOBAL 1u
#define OBJ_SYMBOL_FUNCTION 2u /* otherwise a data object */
#define OBJ_SYMBOL_DLLEXPORT 4u /* Windows: also listed in .drectve */
#define OBJ_SYMBOL_WEAK 8u /* a global symbol any strong definition overrides; the linker's own */
#define OBJ_SYMBOL_IFUNC 16u /* this definition is a resolver (STT_GNU_IFUNC): the linker's own */
#define OBJ_SYMBOL_HIDDEN 32u /* visible within the linked image */
#define OBJ_SYMBOL_NO_ARCHIVE_SEARCH 64u /* COFF weak reference with a local fallback */
#define OBJ_SYMBOL_PROTECTED 128u /* an ELF export bound locally within its defining image */
#define OBJ_SYMBOL_SECTION 256u /* ELF section-relative addends name offsets in this section */

static inline uint32_t object_symbol_flags(const IrSymbol *symbol) {
    uint32_t flags = symbol->kind == IR_SYMBOL_FUNCTION ? OBJ_SYMBOL_FUNCTION : 0;
    if (ir_symbol_exported(symbol)) flags |= OBJ_SYMBOL_GLOBAL;
    if (symbol->flags & IR_SYMBOL_DLLEXPORT) flags |= OBJ_SYMBOL_DLLEXPORT;
    return flags;
}

typedef struct {
    const char *name;
    uint32_t flags;
    uint32_t section; /* index into Object.sections, or OBJ_UNDEF/OBJ_COMMON/OBJ_ABS */
    uint64_t offset;  /* OBJ_COMMON: the symbol's required alignment; OBJ_ABS: its fixed value */
    uint64_t size;    /* byte size, also used to allocate OBJ_COMMON symbols */
} ObjSymbol;

#define OBJ_UNDEF 0xffffffffu
#define OBJ_COMMON 0xfffffffeu /* a tentative definition, still to be placed in .bss by the linker */
#define OBJ_ABS 0xfffffffdu    /* a fixed value, not an address in any section */

typedef struct {
    const char *name, *target;
} ObjAlias;

typedef struct {
    Arena *arena; /* not owned: the caller's, released once the object is written */
    VECTOR(ObjSection) sections;
    VECTOR(ObjSymbol) symbols;
    VECTOR(ObjAlias) exports; /* COFF exports. A null target means no explicit alias. */
    VECTOR(ObjAlias) aliases; /* COFF fallback names. */
    VECTOR(const char *) forced_symbols; /* COFF /include directives. */
    VECTOR(uint32_t) safe_handlers; /* i386 COFF .sxdata entries, remapped to symbols. */
    bool safe_seh;
    bool unsupported_exports;
    bool executable_stack; /* Explicit ELF .note.GNU-stack request. */
    uint32_t elf_flags; /* Architecture-specific e_flags, currently used by RISC-V. */
    Map section_names; /* Builders only. Input files may repeat names. */
    Map symbol_names; /* Used by object builders and ELF symbol versioning. */
} Object;

/* Both archive modes skip section payloads and relocations. */
typedef enum {
    OBJECT_FULL,
    OBJECT_INDEX,       /* Index every definition for external archive users. */
    OBJECT_DEFINITIONS  /* Only definitions the linker can actually select. */
} ObjectReadMode;

const char *object_read(Object *object, IrTarget target, const char *data, size_t length, ObjectReadMode mode);
char *object_write(const Object *object, IrTarget target, size_t *length);

void object_init(Object *object, Arena *arena);

/* Release section buffers before the arena. */
void object_free(Object *object);

/* Finds or creates a section by name; new ones start with the given flags
 * and 1-byte alignment. */
ObjSection *object_section(Object *object, const char *name, uint32_t flags);

/* Internal relocation targets are referenced by index only. */
uint32_t object_label(Object *object, const char *name, uint32_t section, uint64_t offset);

/* Finds or creates an undefined symbol by name (for a reference that turns
 * out to be external); object_define below turns it into a defined one. */
uint32_t object_symbol(Object *object, const char *name);
void object_define(Object *object, uint32_t symbol, uint32_t section, uint64_t offset,
                   uint32_t flags);

/* Appends a relocation at the section's current length and, for ELF/COFF
 * formats that store the addend in the bytes themselves rather than the
 * relocation record, the caller is responsible for also writing it there. */
void object_reloc(ObjSection *section, Arena *arena, uint32_t symbol, uint8_t kind,
                  int64_t addend);

/* COFF groups contributions by the part before the first dollar sign. */
static inline bool coff_section_named(const char *name, const char *base) {
    size_t length = strlen(base);
    return !strncmp(name, base, length) && (name[length] == 0 || name[length] == '$');
}

char *elf_write(const Object *object, IrTarget target, size_t *length);
char *coff_write(const Object *object, IrTarget target, size_t *length);
char *macho_write(const Object *object, bool arm64, size_t *length);

/* Readers return NULL on success or a diagnostic owned by the reader. */
const char *elf_read(Object *object, IrTarget target, const char *data, size_t length, ObjectReadMode mode);
const char *coff_read(Object *object, IrTarget target, const char *data, size_t length, bool symbols_only);
const char *macho_read(Object *object, bool arm64, const char *data, size_t length, bool symbols_only);

#endif
