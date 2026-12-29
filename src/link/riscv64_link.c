/* RISC-V ELF relocation fields, after symbol and GOT resolution. */
#include <stdlib.h>
#include <string.h>

#include "object/bytes.h"
#include "object/elf_format.h"
#include "riscv64_link.h"

typedef struct {
    uint32_t start, end, kept, removed; /* removed includes preceding padding */
} AlignmentPadding;

typedef struct {
    VECTOR(AlignmentPadding) entries;
} SectionPadding;

static uint64_t read_field(const char *field, unsigned width) {
    uint64_t value = 0;
    unsigned index;
    for (index = 0; index < width; index++) value |= (uint64_t)(uint8_t)field[index] << (8 * index);
    return value;
}

static int compare_padding(const void *left, const void *right) {
    const AlignmentPadding *first = left, *second = right;
    return (first->start > second->start) - (first->start < second->start);
}

static const char *compact_padding(ObjSection *section, SectionPadding *padding, unsigned instruction_align) {
    uint32_t index, previous_end = 0, removed = 0;
    char *bytes = section->data.data;
    if (!(section->flags & OBJ_SECTION_EXEC)) return "RISC-V alignment relocation outside code";
    qsort(padding->entries.data, padding->entries.length, sizeof *padding->entries.data, compare_padding);
    for (index = 0; index < padding->entries.length; index++) {
        AlignmentPadding *entry = &padding->entries.data[index];
        uint32_t reserved = entry->end - entry->start, start, written;
        uint64_t alignment = 1, minimum;
        while (alignment <= reserved) alignment *= 2;
        minimum = alignment - reserved;
        if (entry->start < previous_end || entry->start % instruction_align || alignment > section->align ||
            (minimum != 4 && minimum != instruction_align))
            return "invalid RISC-V alignment padding";
        /* Each input contribution starts at its declared section alignment. */
        start = entry->start - removed;
        entry->kept = (0u - start) & (uint32_t)(alignment - 1);
        if (entry->kept > reserved || entry->kept % instruction_align)
            return "insufficient RISC-V alignment padding";
        memmove(bytes + previous_end - removed, bytes + previous_end, entry->start - previous_end);
        for (written = 0; written + 4 <= entry->kept; written += 4)
            put_u32(bytes + start + written, 0x00000013u); /* nop */
        if (written != entry->kept) put_u16(bytes + start + written, 0x0001u); /* c.nop */
        removed += reserved - entry->kept;
        entry->removed = removed;
        previous_end = entry->end;
    }
    memmove(bytes + previous_end - removed, bytes + previous_end, section->data.length - previous_end);
    section->data.length -= removed;
    return NULL;
}

static uint32_t next_padding(const SectionPadding *padding, uint64_t offset) {
    const AlignmentPadding *entries = padding->entries.data;
    uint32_t first = 0, last = padding->entries.length;
    while (first < last) {
        uint32_t middle = first + (last - first) / 2;
        if (entries[middle].end <= offset) first = middle + 1;
        else last = middle;
    }
    return first;
}

/* A label on deleted padding follows the first byte after the deletion. */
static uint64_t compact_offset(const SectionPadding *padding, uint64_t offset) {
    const AlignmentPadding *entries = padding->entries.data;
    uint32_t first = next_padding(padding, offset);
    if (first < padding->entries.length && offset > entries[first].start + entries[first].kept)
        offset = entries[first].start + entries[first].kept;
    return offset - (first ? entries[first - 1].removed : 0);
}

const char *riscv64_resolve_alignment(Object *object) {
    SectionPadding *padding = arena_alloc(object->arena, (size_t)object->sections.length * sizeof *padding);
    unsigned instruction_align = object->elf_flags & EF_RISCV_RVC ? 2 : 4;
    uint32_t section_index, index;
    for (section_index = 0; section_index < object->sections.length; section_index++) {
        ObjSection *section = &object->sections.data[section_index];
        uint32_t kept = 0;
        for (index = 0; index < section->relocs.length; index++) {
            ObjReloc reloc = section->relocs.data[index];
            if (reloc.kind == OBJ_REL_RISCV_ALIGN) {
                AlignmentPadding entry = {.start = reloc.offset, .end = reloc.offset + (uint32_t)reloc.addend};
                VECTOR_PUSH(object->arena, padding[section_index].entries, entry);
            } else {
                section->relocs.data[kept++] = reloc;
            }
        }
        section->relocs.length = kept;
        if (padding[section_index].entries.length) {
            const char *error = compact_padding(section, &padding[section_index], instruction_align);
            if (error) return error;
        }
    }
    for (section_index = 0; section_index < object->sections.length; section_index++) {
        ObjSection *section = &object->sections.data[section_index];
        for (index = 0; index < section->relocs.length; index++) {
            ObjReloc *reloc = &section->relocs.data[index];
            const ObjSymbol *symbol = &object->symbols.data[reloc->symbol];
            const SectionPadding *positions = &padding[section_index];
            uint32_t next = next_padding(positions, reloc->offset);
            uint64_t end = (uint64_t)reloc->offset + riscv_reloc_width(reloc->kind);
            if (next < positions->entries.length && end > positions->entries.data[next].start)
                return "relocation overlaps RISC-V alignment padding";
            if (next) reloc->offset -= positions->entries.data[next - 1].removed;
            if ((symbol->flags & OBJ_SYMBOL_SECTION) && reloc->addend >= 0)
                reloc->addend = (int64_t)compact_offset(&padding[symbol->section], (uint64_t)reloc->addend);
        }
    }
    for (index = 0; index < object->symbols.length; index++) {
        ObjSymbol *symbol = &object->symbols.data[index];
        const SectionPadding *positions;
        uint64_t start, end;
        if (symbol->section >= object->sections.length || !padding[symbol->section].entries.length) continue;
        positions = &padding[symbol->section];
        if (symbol->size > UINT64_MAX - symbol->offset) return "RISC-V symbol range overflows";
        start = compact_offset(positions, symbol->offset);
        end = compact_offset(positions, symbol->offset + symbol->size);
        symbol->offset = start;
        symbol->size = end - start;
    }
    return NULL;
}

const char *riscv64_apply_uleb128(char *field, size_t available, uint64_t value) {
    unsigned length, index;
    for (length = 0; length < available && length < 10; length++)
        if (!((uint8_t)field[length] & 0x80)) break;
    if (length == available || length == 10) return "invalid RISC-V ULEB128 relocation field";
    length++;
    if (length < 10 && value >> (7 * length)) return "RISC-V ULEB128 relocation out of range";
    for (index = 0; index < length; index++, value >>= 7)
        field[index] = (char)((value & 0x7f) | (index + 1 < length ? 0x80 : 0));
    return NULL;
}

const char *riscv64_apply_relocation(char *field, uint8_t kind, uint64_t value) {
    unsigned width = riscv_reloc_width(kind);
    uint32_t mask, immediate, low = (uint32_t)value;
    uint64_t high;

    if (kind >= OBJ_REL_RISCV_ADD8 && kind <= OBJ_REL_RISCV_SUB64) {
        uint64_t contents = read_field(field, width);
        put_word(field, kind <= OBJ_REL_RISCV_ADD64 ? contents + value : contents - value, width);
        return NULL;
    }
    if (kind >= OBJ_REL_RISCV_SET8 && kind <= OBJ_REL_RISCV_SET32) {
        put_word(field, value, width);
        return NULL;
    }
    switch (kind) {
    case OBJ_REL_RISCV_SUB6: case OBJ_REL_RISCV_SET6: {
        uint8_t contents = (uint8_t)*field;
        if (kind == OBJ_REL_RISCV_SUB6) value = contents - value;
        *field = (char)((contents & 0xc0) | (value & 0x3f));
        return NULL;
    }
    case OBJ_REL_ABS32:
        if (value > UINT32_MAX && !fits_signed_field(value, 32)) return "RISC-V absolute relocation out of range";
        put_u32(field, low);
        return NULL;
    case OBJ_REL_ABS64:
        put_u64(field, value);
        return NULL;
    case OBJ_REL_PC32:
        if (!fits_signed_field(value, 32)) return "RISC-V PREL32 relocation out of range";
        put_u32(field, low);
        return NULL;
    case OBJ_REL_RISCV_HI20: case OBJ_REL_RISCV_PCREL_HI20:
    case OBJ_REL_RISCV_GOT_HI20: case OBJ_REL_RISCV_TLS_GOT_HI20:
    case OBJ_REL_RISCV_TLS_GD_HI20: case OBJ_REL_RISCV_TPREL_HI20:
    case OBJ_REL_RISCV_CALL:
        /* LO12 is sign extended by the instruction. Carry its top bit
         * into the high word before checking the range. */
        high = (value + 0x800) & ~UINT64_C(0xfff);
        if (!fits_signed_field(high, 32)) return "RISC-V HI20 relocation out of range";
        if (kind == OBJ_REL_RISCV_CALL) {
            uint32_t call = read_u32(field + 4);
            if (value & 1) return "unaligned RISC-V call target";
            put_u32(field + 4, (call & 0x000fffff) | low << 20);
            width = 4;
        }
        mask = 0xfffff000u;
        immediate = (uint32_t)high;
        break;
    case OBJ_REL_RISCV_LO12_I: case OBJ_REL_RISCV_PCREL_LO12_I: case OBJ_REL_RISCV_TPREL_LO12_I:
        mask = 0xfff00000u;
        immediate = low << 20;
        break;
    case OBJ_REL_RISCV_LO12_S: case OBJ_REL_RISCV_PCREL_LO12_S: case OBJ_REL_RISCV_TPREL_LO12_S:
        mask = 0xfe000f80u;
        immediate = (low & 0xfe0) << 20 | (low & 0x1f) << 7;
        break;
    case OBJ_REL_RISCV_BRANCH:
        if ((value & 1) || !fits_signed_field(value, 13)) return "RISC-V branch out of range or unaligned";
        mask = 0xfe000f80u;
        immediate = (low & 0x1000) << 19 | (low & 0x7e0) << 20 |
                    (low & 0x1e) << 7 | (low & 0x800) >> 4;
        break;
    case OBJ_REL_RISCV_JAL:
        if ((value & 1) || !fits_signed_field(value, 21)) return "RISC-V jump out of range or unaligned";
        mask = 0xfffff000u;
        immediate = (low & 0x100000) << 11 | (low & 0x7fe) << 20 |
                    (low & 0x800) << 9 | (low & 0xff000);
        break;
    case OBJ_REL_RISCV_RVC_BRANCH:
        if ((value & 1) || !fits_signed_field(value, 9)) return "RISC-V compressed branch out of range or unaligned";
        mask = 0x1c7c;
        immediate = (low & 0x100) << 4 | (low & 0x18) << 7 | (low & 0xc0) >> 1 |
                    (low & 0x6) << 2 | (low & 0x20) >> 3;
        break;
    case OBJ_REL_RISCV_RVC_JUMP:
        if ((value & 1) || !fits_signed_field(value, 12)) return "RISC-V compressed jump out of range or unaligned";
        mask = 0x1ffc;
        immediate = (low & 0x800) << 1 | (low & 0x10) << 7 | (low & 0x300) << 1 |
                    (low & 0x400) >> 2 | (low & 0x40) << 1 | (low & 0x80) >> 1 |
                    (low & 0xe) << 2 | (low & 0x20) >> 3;
        break;
    default: return "unsupported RISC-V relocation in the ELF linker";
    }
    put_word(field, ((uint32_t)read_field(field, width) & ~mask) | immediate, width);
    return NULL;
}
