/* Read ELF dynamic symbols from program headers, even in stripped libraries. */
#include <stdlib.h>
#include <string.h>

#include "object/bytes.h"
#include "object/elf_format.h"
#include "object/object.h"
#include "shared.h"

typedef struct {
    uint64_t vaddr, offset, filesz, memsz, align;
} LoadSegment;

typedef struct { uint64_t address, size; } RelocationTable;

static uint64_t read_word(const char *data, bool elf32) {
    return elf32 ? read_u32(data) : read_u64(data);
}

static bool vaddr_span(const LoadSegment *loads, uint32_t count, uint64_t vaddr, uint64_t *offset, uint64_t *size) {
    uint32_t index;
    for (index = 0; index < count; index++) {
        const LoadSegment *load = &loads[index];
        if (vaddr >= load->vaddr && vaddr - load->vaddr < load->filesz) {
            uint64_t displacement = vaddr - load->vaddr;
            *offset = load->offset + displacement;
            *size = load->filesz - displacement;
            return true;
        }
    }
    return false;
}

static bool sysv_symbol_count(const char *table, uint64_t size, uint32_t *count) {
    uint32_t buckets, chains;
    if (size < 8) return false;
    buckets = read_u32(table);
    chains = read_u32(table + 4);
    if (!bytes_fit(size, 8, 4ull * ((uint64_t)buckets + chains))) return false;
    *count = chains;
    return true;
}

static bool gnu_symbol_count(const char *table, uint64_t size, uint64_t symbol_limit,
                             unsigned word_size, uint32_t *count, bool *has_exports) {
    uint32_t buckets, symbol_offset, bloom_words, highest = 0, index;
    uint64_t bucket_start, chain_start, symbol;
    if (size < 16) return false;
    buckets = read_u32(table);
    symbol_offset = read_u32(table + 4);
    bloom_words = read_u32(table + 8);
    if (!buckets || !bloom_words || (bloom_words & (bloom_words - 1)) || symbol_offset > symbol_limit)
        return false;
    bucket_start = 16 + (uint64_t)word_size * bloom_words;
    chain_start = bucket_start + 4ull * buckets;
    if (chain_start > size) return false;
    for (index = 0; index < buckets; index++) {
        uint32_t start = read_u32(table + bucket_start + 4ull * index);
        if (!start) continue;
        if (start < symbol_offset || start >= symbol_limit) return false;
        if (start > highest) highest = start;
    }
    *has_exports = highest != 0;
    if (!*has_exports) {
        *count = symbol_offset;
        return true;
    }
    /* The highest bucket starts the last run of hashed symbols. Its final
     * chain word has the low bit set. Symbols before symbol_offset still
     * occupy entries in the dynamic symbol table. */
    for (symbol = highest; symbol < symbol_limit && symbol < UINT32_MAX; symbol++) {
        uint64_t word = chain_start + 4 * (symbol - symbol_offset);
        if (!bytes_fit(size, word, 4)) return false;
        if (read_u32(table + word) & 1) {
            *count = (uint32_t)(symbol + 1);
            return true;
        }
    }
    return false;
}

static bool count_relocation_symbols(const char *data, const LoadSegment *loads, uint32_t load_count,
                                     RelocationTable table, bool elf32, bool rela,
                                     uint64_t symbol_limit, uint32_t *count) {
    unsigned word_size = elf32 ? 4 : 8, stride = (rela ? 3 : 2) * word_size;
    uint64_t offset, span, cursor;
    if (!table.size) return true;
    if (!vaddr_span(loads, load_count, table.address, &offset, &span) ||
        table.size > span || table.size % stride) return false;
    for (cursor = 0; cursor < table.size; cursor += stride) {
        uint64_t info = read_word(data + offset + cursor + word_size, elf32);
        uint64_t index = info >> (elf32 ? 8 : 32);
        if (index >= symbol_limit || index >= UINT32_MAX) return false;
        if (index >= *count) *count = (uint32_t)index + 1;
    }
    return true;
}

const char *shared_library_read(SharedLibrary *library, Arena *arena, const char *data, size_t length,
                                const char *fallback_name) {
    uint16_t e_type, e_machine, e_phnum, e_phentsize;
    unsigned word_size, symbol_size;
    bool elf32;
    uint64_t e_phoff;
    uint32_t index;
    LoadSegment *loads = NULL;
    uint32_t load_count = 0;
    bool have_dynamic = false, symbolic = false;
    uint64_t dyn_offset = 0, dyn_size = 0;
    uint64_t strtab_vaddr = 0, symtab_vaddr = 0, hash_vaddr = 0, gnu_hash_vaddr = 0;
    uint64_t strsz = 0, soname_off = 0;
    bool have_strtab = false, have_symtab = false, have_hash = false, have_gnu_hash = false, have_soname = false;
    uint64_t strtab_offset, symtab_offset, hash_offset, strtab_size, symtab_size, hash_size, cursor;
    RelocationTable rel = {0}, rela = {0}, plt = {0};
    uint64_t plt_type = 0;
    uint32_t symbol_count, export_limit;
    bool has_exports = true;
    const char *error = NULL;

    *library = (SharedLibrary){0};

    if (length < 16) return "truncated ELF identification";
    if ((uint8_t)data[0] != 0x7f || data[1] != 'E' || data[2] != 'L' || data[3] != 'F')
        return "not an ELF file";
    if ((data[4] != 1 && data[4] != 2) || data[5] != 1) return "not a little-endian ELF file";
    elf32 = data[4] == 1;
    if (length < elf_header_size(elf32)) return "truncated ELF header";
    e_type = read_u16(data + 16);
    e_machine = read_u16(data + 18);
    if (e_type != ET_DYN) return "not a shared object (ET_DYN) ELF file";
    if (elf32 ? e_machine != ELF_MACHINE_386
              : e_machine != ELF_MACHINE_X86_64 && e_machine != ELF_MACHINE_ARM64 && e_machine != ELF_MACHINE_RISCV)
        return "unsupported ELF shared object architecture";
    if (e_machine == ELF_MACHINE_RISCV &&
        (read_u32(data + 48) & ~(uint32_t)EF_RISCV_RVC) != EF_RISCV_FLOAT_ABI_DOUBLE)
        return "the RISC-V linker requires LP64D shared objects";
    library->elf_machine = e_machine;
    word_size = elf32 ? 4 : 8;
    symbol_size = elf_symbol_size(elf32);
    e_phoff = read_word(data + (elf32 ? 28 : 32), elf32);
    e_phentsize = read_u16(data + (elf32 ? 42 : 54));
    e_phnum = read_u16(data + (elf32 ? 44 : 56));
    if (!e_phnum || e_phentsize != elf_program_header_size(elf32)) return "malformed program header table";
    if (!bytes_fit(length, e_phoff, (uint64_t)e_phnum * e_phentsize)) return "truncated program header table";

    loads = malloc((size_t)e_phnum * sizeof *loads);
    if (!loads) abort();
    for (index = 0; index < e_phnum; index++) {
        const char *phdr = data + e_phoff + (uint64_t)index * e_phentsize;
        uint32_t p_type = read_u32(phdr);
        if (p_type == PT_LOAD) {
            LoadSegment *load = &loads[load_count++];
            load->vaddr = read_word(phdr + (elf32 ? 8 : 16), elf32);
            load->offset = read_word(phdr + (elf32 ? 4 : 8), elf32);
            load->filesz = read_word(phdr + (elf32 ? 16 : 32), elf32);
            load->memsz = read_word(phdr + (elf32 ? 20 : 40), elf32);
            load->align = read_word(phdr + (elf32 ? 28 : 48), elf32);
            if (!bytes_fit(length, load->offset, load->filesz)) { error = "truncated PT_LOAD segment"; goto done; }
        } else if (p_type == PT_DYNAMIC) {
            have_dynamic = true;
            dyn_offset = read_word(phdr + (elf32 ? 4 : 8), elf32);
            dyn_size = read_word(phdr + (elf32 ? 16 : 32), elf32);
        }
    }
    if (!have_dynamic) { error = "no PT_DYNAMIC segment: not a dynamically usable shared object"; goto done; }
    if (!bytes_fit(length, dyn_offset, dyn_size)) { error = "truncated PT_DYNAMIC segment"; goto done; }

    for (cursor = 0; bytes_fit(dyn_size, cursor, 2 * word_size); cursor += 2 * word_size) {
        const char *dyn = data + dyn_offset + cursor;
        uint64_t tag = read_word(dyn, elf32), value = read_word(dyn + word_size, elf32);
        if (tag == DT_NULL) break;
        switch (tag) {
        case DT_STRTAB: strtab_vaddr = value; have_strtab = true; break;
        case DT_SYMTAB: symtab_vaddr = value; have_symtab = true; break;
        case DT_HASH: hash_vaddr = value; have_hash = true; break;
        case DT_GNU_HASH: gnu_hash_vaddr = value; have_gnu_hash = true; break;
        case DT_REL: rel.address = value; break;
        case DT_RELSZ: rel.size = value; break;
        case DT_RELA: rela.address = value; break;
        case DT_RELASZ: rela.size = value; break;
        case DT_JMPREL: plt.address = value; break;
        case DT_PLTRELSZ: plt.size = value; break;
        case DT_PLTREL: plt_type = value; break;
        case DT_STRSZ: strsz = value; break;
        case DT_SYMENT:
            if (value != symbol_size) { error = "invalid dynamic symbol entry size"; goto done; }
            break;
        case DT_SONAME: soname_off = value; have_soname = true; break;
        case DT_SYMBOLIC: symbolic = true; break;
        case DT_FLAGS: symbolic |= (value & DF_SYMBOLIC) != 0; break;
        default: break;
        }
    }
    if (!have_strtab || !have_symtab) { error = "shared object has no dynamic string/symbol table"; goto done; }
    if (!have_hash && !have_gnu_hash) { error = "shared object has neither DT_HASH nor DT_GNU_HASH"; goto done; }

    if (!vaddr_span(loads, load_count, strtab_vaddr, &strtab_offset, &strtab_size)) {
        error = "dynamic string table outside any PT_LOAD segment";
        goto done;
    }
    if (!vaddr_span(loads, load_count, symtab_vaddr, &symtab_offset, &symtab_size)) {
        error = "dynamic symbol table outside any PT_LOAD segment";
        goto done;
    }
    if (!vaddr_span(loads, load_count, have_hash ? hash_vaddr : gnu_hash_vaddr, &hash_offset, &hash_size)) {
        error = "symbol hash outside any PT_LOAD segment";
        goto done;
    }
    if (!strsz || strsz > strtab_size) { error = "truncated dynamic string table"; goto done; }
    if (data[strtab_offset + strsz - 1]) { error = "unterminated dynamic string table"; goto done; }
    if (symtab_offset < strtab_offset && symtab_size > strtab_offset - symtab_offset)
        symtab_size = strtab_offset - symtab_offset;
    if (hash_offset < symtab_offset && hash_size > symtab_offset - hash_offset)
        hash_size = symtab_offset - hash_offset;
    if (hash_offset < strtab_offset && hash_size > strtab_offset - hash_offset)
        hash_size = strtab_offset - hash_offset;
    if (have_hash) {
        if (!sysv_symbol_count(data + hash_offset, hash_size, &symbol_count)) {
            error = "invalid SysV dynamic symbol hash";
            goto done;
        }
    } else if (!gnu_symbol_count(data + hash_offset, hash_size, symtab_size / symbol_size,
                                 word_size, &symbol_count, &has_exports)) {
        error = "invalid GNU dynamic symbol hash";
        goto done;
    }
    if ((uint64_t)symbol_count * symbol_size > symtab_size) { error = "truncated dynamic symbol table"; goto done; }
    export_limit = symbol_count;
    /* With no hashed exports, GNU hash may omit the tail of undefined symbols. */
    if (!has_exports) {
        uint64_t symbol_limit = symtab_size / symbol_size;
        if ((plt.size && plt_type != DT_REL && plt_type != DT_RELA) ||
            !count_relocation_symbols(data, loads, load_count, rel, elf32, false, symbol_limit, &symbol_count) ||
            !count_relocation_symbols(data, loads, load_count, rela, elf32, true, symbol_limit, &symbol_count) ||
            !count_relocation_symbols(data, loads, load_count, plt, elf32, plt_type == DT_RELA,
                                      symbol_limit, &symbol_count)) {
            error = "invalid dynamic relocation table";
            goto done;
        }
    }

    if (have_soname) {
        if (soname_off >= strsz) { error = "malformed DT_SONAME"; goto done; }
        library->soname = arena_strndup(arena, data + strtab_offset + soname_off,
                                        strlen(data + strtab_offset + soname_off));
    } else {
        library->soname = arena_strndup(arena, fallback_name, strlen(fallback_name));
    }

    for (index = 1; index < symbol_count; index++) {
        ElfSymbol entry = elf_read_symbol(data + symtab_offset + (uint64_t)index * symbol_size, elf32);
        SharedSymbol symbol = {0};
        if (index >= export_limit && entry.section != SHN_UNDEF) continue;
        if (entry.binding != STB_GLOBAL && entry.binding != STB_WEAK) continue;
        if (entry.visibility != STV_DEFAULT && entry.visibility != STV_PROTECTED) continue;
        if (entry.name >= strsz) { error = "malformed dynamic symbol name"; goto done; }
        if (!data[strtab_offset + entry.name]) continue; /* the empty name: never a real export */
        symbol.name = arena_strndup(arena, data + strtab_offset + entry.name,
                                    strlen(data + strtab_offset + entry.name));
        if (entry.section == SHN_UNDEF) {
            VECTOR_PUSH(arena, library->imports, symbol.name);
            continue;
        }
        symbol.function = (entry.type == STT_FUNC || entry.type == STT_GNU_IFUNC);
        symbol.weak = (entry.binding == STB_WEAK);
        symbol.tls = (entry.type == STT_TLS);
        if (entry.type == STT_OBJECT && entry.visibility == STV_DEFAULT && !symbolic && entry.section < SHN_LORESERVE) {
            uint64_t value = entry.value, size = entry.size;
            uint32_t load_index;
            for (load_index = 0; size && load_index < load_count; load_index++) {
                const LoadSegment *load = &loads[load_index];
                uint64_t align = load->align;
                if (value < load->vaddr || !bytes_fit(load->memsz, value - load->vaddr, size)) continue;
                if (!align || (align & (align - 1))) align = 1;
                if (value && (value & (0 - value)) < align) align = value & (0 - value);
                if (align <= UINT32_MAX) {
                    symbol.copy_size = size;
                    symbol.copy_align = (uint32_t)align;
                    symbol.copy_address = value;
                }
                break;
            }
        }
        VECTOR_PUSH(arena, library->symbols, symbol);
    }

done:
    free(loads);
    return error;
}
