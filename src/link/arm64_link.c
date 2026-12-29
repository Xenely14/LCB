/* Shared AArch64 branch stubs and instruction fields for ELF, PE and Mach-O. */
#include "object/bytes.h"
#include "link.h"

static uint64_t arm64_page_difference(uint64_t address, uint64_t place) {
    /* ADRP uses architectural 4 KiB pages regardless of segment alignment. */
    return (address & ~UINT64_C(0xfff)) - (place & ~UINT64_C(0xfff));
}

static uint32_t arm64_adr_immediate(uint64_t value) {
    return ((uint32_t)value & 3) << 29 | ((uint32_t)(value >> 2) & 0x7ffffu) << 5;
}

/* ADRP x16, LDR from the slot, BR through the loaded pointer. ELF uses
 * x17 for the branch target. PE and Mach-O reuse x16. */
const char *link_arm64_stub(char *bytes, uint64_t place, uint64_t slot, bool elf) {
    uint64_t difference = arm64_page_difference(slot, place);
    uint32_t reg = elf ? 17 : 16;
    if (!fits_signed_field(difference, 33)) return "AArch64 import slot is outside ADRP range";
    if (slot & 7) return "unaligned AArch64 import slot";
    put_u32(bytes, 0x90000010u | arm64_adr_immediate(difference >> 12));
    put_u32(bytes + 4, 0xf9400200u | (uint32_t)(slot & 0xfff) << 7 | reg);
    put_u32(bytes + 8, 0xd61f0000u | reg << 5);
    return NULL;
}

const char *link_arm64_relocate(Buffer *output, size_t offset, const ObjReloc *reloc,
                                uint64_t value, uint64_t place, bool undefined_weak) {
    uint8_t kind = reloc->kind;
    uint64_t relative = value - place;
    uint32_t instruction, mask, immediate;
    unsigned bits, shift, position;

    switch (kind) {
    case OBJ_REL_ABS32:
        if (value > UINT32_MAX && !fits_signed_field(value, 32)) return "AArch64 ABS32 relocation out of range";
        write_u32_at(output, offset, (uint32_t)value);
        return NULL;
    case OBJ_REL_ARM64_ABS16:
        if (value > UINT16_MAX && !fits_signed_field(value, 16)) return "AArch64 ABS16 relocation out of range";
        write_u16_at(output, offset, (uint16_t)value);
        return NULL;
    default: break;
    }

    if (undefined_weak) relative = (uint64_t)reloc->addend;
    switch (kind) {
    case OBJ_REL_ARM64_PREL64: write_u64_at(output, offset, relative); return NULL;
    case OBJ_REL_PC32:
        if (!fits_signed_field(relative, 32)) return "AArch64 PREL32 relocation out of range";
        write_u32_at(output, offset, (uint32_t)relative);
        return NULL;
    case OBJ_REL_ARM64_PREL16:
        if (!fits_signed_field(relative, 16)) return "AArch64 PREL16 relocation out of range";
        write_u16_at(output, offset, (uint16_t)relative);
        return NULL;
    default: break;
    }
    if (place & 3) return "AArch64 instruction relocation is not four-byte aligned";

    instruction = read_u32(output->data + offset);
    switch (kind) {
    case OBJ_REL_ARM64_ADR21:
    case OBJ_REL_ARM64_TLSDESC_ADR:
    case OBJ_REL_ARM64_ADRP:
    case OBJ_REL_ARM64_ADRP_NC:
    case OBJ_REL_ARM64_GOT_PAGE:
    case OBJ_REL_ARM64_TLS_IE_PAGE:
    case OBJ_REL_ARM64_TLSDESC_PAGE:
        if (kind != OBJ_REL_ARM64_ADR21 && kind != OBJ_REL_ARM64_TLSDESC_ADR) {
            uint64_t page_difference;
            if (undefined_weak && !reloc->addend) {
                write_u32_at(output, offset, 0xd2800000u | (instruction & 31)); /* movz Xd, #0 */
                return NULL;
            }
            if (undefined_weak) value = place + (uint64_t)reloc->addend;
            page_difference = arm64_page_difference(value, place);
            if (kind != OBJ_REL_ARM64_ADRP_NC && !fits_signed_field(page_difference, 33))
                return "AArch64 ADRP relocation out of range";
            relative = page_difference >> 12;
        } else if (!fits_signed_field(relative, 21)) {
            return "AArch64 ADR relocation out of range";
        }
        mask = (3u << 29) | (0x7ffffu << 5);
        immediate = arm64_adr_immediate(relative);
        write_u32_at(output, offset, (instruction & ~mask) | immediate);
        return NULL;
    case OBJ_REL_ARM64_TLS_LE_HI12:
    case OBJ_REL_ARM64_TLS_LE_LO12:
    case OBJ_REL_ARM64_TLS_LE_LO12_NC:
        shift = kind == OBJ_REL_ARM64_TLS_LE_HI12 ? 12 : 0;
        if (kind != OBJ_REL_ARM64_TLS_LE_LO12_NC && value >= (UINT64_C(1) << (12 + shift)))
            return "AArch64 Local Exec TLS relocation out of range";
        mask = 0xfffu << 10;
        immediate = (uint32_t)((value >> shift) & 0xfff) << 10;
        write_u32_at(output, offset, (instruction & ~mask) | immediate);
        return NULL;
    case OBJ_REL_ARM64_LO12: case OBJ_REL_ARM64_LO12_16: case OBJ_REL_ARM64_LO12_32:
    case OBJ_REL_ARM64_LO12_64: case OBJ_REL_ARM64_LO12_128: case OBJ_REL_ARM64_GOT_LO12:
    case OBJ_REL_ARM64_TLS_IE_LO12:
    case OBJ_REL_ARM64_TLSDESC_LOAD: case OBJ_REL_ARM64_TLSDESC_ADD:
        shift = kind == OBJ_REL_ARM64_TLSDESC_ADD ? 0u :
                kind > OBJ_REL_ARM64_LO12_128 ? 3u : (unsigned)(kind - OBJ_REL_ARM64_LO12);
        if (value & ((UINT64_C(1) << shift) - 1)) return "AArch64 load/store relocation target is misaligned";
        mask = 0xfffu << 10;
        immediate = (uint32_t)((value & 0xfff) >> shift) << 10;
        write_u32_at(output, offset, (instruction & ~mask) | immediate);
        return NULL;
    case OBJ_REL_ARM64_BRANCH14: bits = 14; position = 5; break;
    case OBJ_REL_ARM64_BRANCH19: case OBJ_REL_ARM64_TLS_IE_LITERAL:
    case OBJ_REL_ARM64_TLSDESC_LITERAL: bits = 19; position = 5; break;
    case OBJ_REL_ARM64_CALL26:
    case OBJ_REL_ARM64_JUMP26:
        if (undefined_weak) {
            write_u32_at(output, offset, 0xd503201fu); /* nop */
            return NULL;
        }
        bits = 26;
        position = 0;
        break;
    default: return "unsupported AArch64 instruction relocation";
    }
    if ((relative & 3) || !fits_signed_field(relative, bits + 2))
        return "AArch64 branch or literal relocation is out of range or unaligned";
    mask = ((1u << bits) - 1) << position;
    immediate = ((uint32_t)(relative >> 2) << position) & mask;
    write_u32_at(output, offset, (instruction & ~mask) | immediate);
    return NULL;
}
