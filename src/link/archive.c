#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "archive.h"
#include "implib.h"
#include "ir/heap.h"

void archive_init(Archive *archive, Arena *arena) {
    memset(archive, 0, sizeof *archive);
    archive->arena = arena;
}

#define AR_MAGIC "!<arch>\n"
#define AR_HEADER_SIZE 60

/* A decimal field may have trailing spaces. */
static int64_t parse_decimal(const char *field, size_t length) {
    int64_t value = 0;
    size_t index = 0;
    while (index < length && field[index] != ' ') {
        if (field[index] < '0' || field[index] > '9') return -1;
        value = value * 10 + (field[index] - '0');
        index++;
    }
    while (index < length) {
        if (field[index] != ' ') return -1;
        index++;
    }
    return value;
}

static void add_member(Archive *archive, const char *name, size_t name_length, const char *data, size_t size) {
    static const char *const indexes[] = {"__.SYMDEF", "__.SYMDEF SORTED", "__.SYMDEF_64", "__.SYMDEF_64 SORTED"};
    ArchiveMember member;
    size_t index;
    for (index = 0; index < sizeof indexes / sizeof *indexes; index++)
        if (strlen(indexes[index]) == name_length && !memcmp(name, indexes[index], name_length)) return;
    member.name = arena_strndup(archive->arena, name, name_length);
    member.data = data;
    member.length = size;
    VECTOR_PUSH(archive->arena, archive->members, member);
}

const char *ar_read(Archive *archive, const char *data, size_t length) {
    size_t offset = strlen(AR_MAGIC);
    const char *names = NULL; /* the "//" long-name table, if the archive has one */
    size_t names_length = 0;

    if (length < offset || memcmp(data, AR_MAGIC, offset)) return "not a Unix ar archive";

    while (offset < length) {
        const char *header = data + offset;
        const char *name_field = header, *size_field = header + 48;
        int64_t size;
        size_t data_offset;
        if (length - offset < AR_HEADER_SIZE) return "truncated archive member header";
        if (header[58] != '`' || header[59] != '\n') return "malformed archive member header";
        size = parse_decimal(size_field, 10);
        if (size < 0) return "malformed archive member size";
        data_offset = offset + AR_HEADER_SIZE;
        if (length - data_offset < (uint64_t)size) return "truncated archive member";
        if (!memcmp(name_field, "#1/", 3)) {
            int64_t embedded = parse_decimal(name_field + 3, 13);
            const char *name = data + data_offset, *terminator;
            size_t name_length;
            if (embedded <= 0 || embedded > size) return "invalid BSD archive member name length";
            terminator = memchr(name, 0, (size_t)embedded);
            name_length = terminator ? (size_t)(terminator - name) : (size_t)embedded;
            if (!name_length) return "empty BSD archive member name";
            add_member(archive, name, name_length, name + (size_t)embedded, (size_t)(size - embedded));
        } else if (name_field[0] == '/' && name_field[1] == '/') {
            names = data + data_offset;
            names_length = (size_t)size;
        } else if (name_field[0] == '/' && name_field[1] != ' ' &&
                   memcmp(name_field, "/SYM64/", 7) && memcmp(name_field, "/<ECSYMBOLS>/", 13)) {
            /* GNU terminates long names with a newline, Microsoft with NUL. */
            int64_t table_offset = parse_decimal(name_field + 1, 15);
            const char *entry;
            size_t remaining, name_length = 0;
            if (table_offset < 0 || !names || (uint64_t)table_offset >= names_length)
                return "archive member name refers outside the long-name table";
            entry = names + table_offset;
            remaining = names_length - (size_t)table_offset;
            while (name_length < remaining && entry[name_length] != '\n' && entry[name_length] != '\0')
                name_length++;
            if (name_length && entry[name_length - 1] == '/') name_length--;
            add_member(archive, entry, name_length, data + data_offset, (size_t)size);
        } else if (name_field[0] != '/') { /* an ordinary short name, GNU's trailing "/" included */
            size_t name_length = 16;
            while (name_length && name_field[name_length - 1] == ' ') name_length--;
            if (name_length && name_field[name_length - 1] == '/') name_length--;
            add_member(archive, name_field, name_length, data + data_offset, (size_t)size);
        } /* Symbol index members are skipped. */
        offset = data_offset + (size_t)size + ((size_t)size % 2); /* members are 2-byte aligned */
    }
    return NULL;
}

const char *ar_add(Archives *archives, Arena *arena, const char *name, const char *data, size_t length) {
    Archive archive = {.arena = arena, .name = name};
    const char *error = ar_read(&archive, data, length);
    if (!error) VECTOR_PUSH(arena, archives->inputs, archive);
    return error;
}

typedef struct {
    const char *archive;
    const ArchiveMember *member;
} Candidate;

typedef struct {
    Candidate *candidate;
    const char *name, *comdat;
    uint32_t previous;
    bool queued; /* Once satisfied or discarded, a definition cannot be needed again. */
} Provider;

typedef struct ArchiveSearch {
    Arena arena;
    Map names;
    VECTOR(Provider) providers;
    MinHeap queue;
    HeapItem position;
} ArchiveSearch;

/* Order requests by pass, then by definition in archive order. References
 * to earlier members wait for the next pass, just as in a full rescan. */
void ar_request(Archives *archives, const char *name) {
    ArchiveSearch *search = archives->active;
    if (!search) return;
    uint32_t index = map_get(&search->names, name, strlen(name));
    while (index) {
        Provider *provider = &search->providers.data[index - 1];
        if (provider->queued) break;
        provider->queued = true;
        double pass = search->position.priority;
        if (index <= search->position.index) pass++;
        heap_push(&search->arena, &search->queue, (HeapItem){pass, index});
        index = provider->previous;
    }
}

static bool scan_member(ArchiveSearch *search, const char *archive, const ArchiveMember *member,
                        IrTarget target, const ArchiveResolver *resolver) {
    Arena scratch = {0};
    Object object;
    bool ok = true;
    if (implib_is_record(member->data, member->length)) return true;
    object_init(&object, &scratch);
    if (!object_read(&object, target, member->data, member->length, OBJECT_DEFINITIONS)) {
        Candidate *candidate = NULL;
        for (uint32_t index = 0; index < object.symbols.length; index++) {
            const ObjSymbol *symbol = &object.symbols.data[index];
            if (!(symbol->flags & OBJ_SYMBOL_GLOBAL) || symbol->section == OBJ_UNDEF) continue;
            const ObjComdat *group = symbol->section < object.sections.length ?
                                     object.sections.data[symbol->section].comdat : NULL;
            const char *comdat = group ? group->key : NULL;
            if (resolver->needed(resolver->context, symbol->name, comdat)) {
                if (candidate) candidate->member = NULL;
                ok = resolver->pull(resolver->context, archive, member);
                break;
            }
            if (!candidate) {
                candidate = arena_alloc(&search->arena, sizeof *candidate);
                candidate->archive = archive;
                candidate->member = member;
            }
            MapSlot *slot = map_intern(&search->arena, &search->names, symbol->name, strlen(symbol->name));
            Provider provider = {.candidate = candidate, .name = slot->key, .previous = slot->value};
            if (comdat) provider.comdat = arena_strndup(&search->arena, comdat, strlen(comdat));
            VECTOR_PUSH(&search->arena, search->providers, provider);
            slot->value = search->providers.length;
        }
    }
    object_free(&object);
    arena_free(&scratch);
    return ok;
}

void ar_pull(Archives *archives, IrTarget target, const ArchiveResolver *resolver) {
    ArchiveSearch search = {0};
    archives->active = &search;
    for (uint32_t index = 0; index < archives->inputs.length; index++) {
        const Archive *archive = &archives->inputs.data[index];
        for (uint32_t item = 0; item < archive->members.length; item++)
            if (!scan_member(&search, archive->name, &archive->members.data[item], target, resolver))
                goto cleanup;
    }
    do {
        while (search.queue.length) {
            search.position = heap_pop(&search.queue);
            Provider *provider = &search.providers.data[search.position.index - 1];
            Candidate *candidate = provider->candidate;
            if (!candidate->member || !resolver->needed(resolver->context, provider->name, provider->comdat))
                continue;
            if (!resolver->pull(resolver->context, candidate->archive, candidate->member)) goto cleanup;
            candidate->member = NULL;
        }
        search.position = (HeapItem){0};
    } while (resolver->fallback && resolver->fallback(resolver->context));
cleanup:
    archives->active = NULL;
    arena_free(&search.arena);
}

const char *ar_member_name(Arena *arena, const char *archive, const ArchiveMember *member) {
    return arena_printf(arena, "%s(%s)", archive, member->name);
}

/* Writes `value`, as decimal text, left-justified and blank-padded across
 * `field_length` bytes -- the layout parse_decimal above expects, and the
 * one the ar format itself uses for every numeric header field. */
static void write_decimal_field(char *field, size_t field_length, uint64_t value) {
    char text[24];
    int written = snprintf(text, sizeof text, "%llu", (unsigned long long)value);
    size_t copy_length = (size_t)written < field_length ? (size_t)written : field_length;
    memset(field, ' ', field_length);
    memcpy(field, text, copy_length);
}

static void write_member_header(Buffer *out, const char *name_field, uint64_t size) {
    char header[AR_HEADER_SIZE];
    memset(header, ' ', sizeof header);
    memcpy(header, name_field, strlen(name_field));
    write_decimal_field(header + 16, 12, 0); /* mtime */
    write_decimal_field(header + 28, 6, 0);  /* uid */
    write_decimal_field(header + 34, 6, 0);  /* gid */
    memcpy(header + 40, "100644", 6);        /* mode (octal text; left-justified like the rest) */
    write_decimal_field(header + 48, 10, size);
    header[58] = '`';
    header[59] = '\n';
    buffer_put(out, header, AR_HEADER_SIZE);
}

typedef enum { AR_GNU, AR_COFF, AR_DARWIN } ArchiveFormat;

typedef struct {
    const char *name;
    uint32_t member;
} ArchiveSymbol;

typedef VECTOR(ArchiveSymbol) ArchiveSymbols;

static const char *index_member(ArchiveSymbols *symbols, Arena *arena, ArchiveFormat format, IrTarget target,
                                const ArchiveMember *member, uint32_t index) {
    const char *bytes = member->data, *error = NULL;
    size_t length = member->length;
    Arena scratch = {0};
    Object object;
    uint32_t ordinal;
    bool pe32 = ir_target_is_win32(target);

    object_init(&object, &scratch);
    if (format == AR_COFF && length >= 6 && !bytes[4] && !bytes[5] && implib_is_record(bytes, length)) {
        ImportRecord import;
        error = implib_read(&import, bytes, length);
        if (!error && (import.pe32 != pe32 || import.arm64 != (target == IR_TARGET_AARCH64_WINDOWS)))
            error = "COFF archive import record has the wrong machine";
        if (!error) {
            ArchiveSymbol symbol = {arena_concat(arena, "__imp_", import.name), index};
            VECTOR_PUSH(arena, *symbols, symbol);
            if (import.type == IMPLIB_CODE) {
                symbol.name = import.name;
                VECTOR_PUSH(arena, *symbols, symbol);
            }
        }
    } else {
        error = object_read(&object, target, bytes, length, OBJECT_INDEX);
    }
    for (ordinal = 0; !error && ordinal < object.symbols.length; ordinal++) {
        const ObjSymbol *input = &object.symbols.data[ordinal];
        ArchiveSymbol symbol;
        if (!(input->flags & OBJ_SYMBOL_GLOBAL) || input->section == OBJ_UNDEF || !*input->name) continue;
        symbol.name = arena_strndup(arena, input->name, strlen(input->name));
        symbol.member = index;
        VECTOR_PUSH(arena, *symbols, symbol);
    }
    object_free(&object);
    arena_free(&scratch);
    return error;
}

static int compare_archive_symbols(const void *left, const void *right) {
    const ArchiveSymbol *a = left, *b = right;
    int order = strcmp(a->name, b->name);
    if (order) return order;
    return (a->member > b->member) - (a->member < b->member);
}

static uint64_t symbol_strings_size(const ArchiveSymbols *symbols) {
    uint64_t length = 0;
    uint32_t index;
    for (index = 0; index < symbols->length; index++) length += strlen(symbols->data[index].name) + 1;
    return length;
}

static void write_number(Buffer *out, uint32_t value, unsigned width, bool little_endian) {
    char field[4];
    unsigned index;
    for (index = 0; index < width; index++) {
        field[little_endian ? index : width - 1 - index] = (char)(uint8_t)value;
        value >>= 8;
    }
    buffer_put(out, field, width);
}

static uint64_t darwin_name_size(size_t length) {
    return round_up(AR_HEADER_SIZE + (uint64_t)length, 8) - AR_HEADER_SIZE;
}

static void write_darwin_header(Buffer *out, const char *name, uint64_t payload_size) {
    char field[17];
    size_t length = strlen(name), embedded = (size_t)darwin_name_size(length);
    snprintf(field, sizeof field, "#1/%u", (unsigned)embedded);
    write_member_header(out, field, embedded + payload_size);
    buffer_put(out, name, length);
    buffer_put(out, "\0\0\0\0\0\0\0", embedded - length);
}

static void write_archive_index(Buffer *out, const ArchiveSymbols *symbols, const uint32_t *offsets,
                                 bool darwin, uint64_t size, uint64_t strings_size) {
    uint32_t index, string_offset = 0;
    size_t end;
    if (darwin) write_darwin_header(out, "__.SYMDEF", size);
    else write_member_header(out, "/", size);
    end = out->length + (size_t)size;
    write_number(out, darwin ? 8 * symbols->length : symbols->length, 4, darwin);
    for (index = 0; index < symbols->length; index++) {
        const ArchiveSymbol *symbol = &symbols->data[index];
        if (darwin) write_number(out, string_offset, 4, true);
        write_number(out, offsets[symbol->member], 4, darwin);
        string_offset += (uint32_t)strlen(symbol->name) + 1;
    }
    if (darwin) write_number(out, (uint32_t)strings_size, 4, true);
    for (index = 0; index < symbols->length; index++)
        buffer_put(out, symbols->data[index].name, strlen(symbols->data[index].name) + 1);
    buffer_put(out, "\0\0\0\0\0\0\0", end - out->length);
}

static void write_coff_index(Buffer *out, const ArchiveSymbols *sorted, const uint32_t *offsets,
                              uint32_t count, uint64_t size) {
    uint32_t index;
    write_member_header(out, "/", size);
    write_number(out, count, 4, true);
    for (index = 0; index < count; index++) write_number(out, offsets[index], 4, true);
    write_number(out, sorted->length, 4, true);
    for (index = 0; index < sorted->length; index++) write_number(out, sorted->data[index].member + 1, 2, true);
    for (index = 0; index < sorted->length; index++)
        buffer_put(out, sorted->data[index].name, strlen(sorted->data[index].name) + 1);
    if (out->length % 2) buffer_put(out, "\0", 1);
}

const char *ar_write(IrTarget target, const ArchiveMember *members, uint32_t count,
                     char **data, size_t *length) {
    ArchiveFormat format = ir_target_is_macos(target) ? AR_DARWIN :
                           ir_target_is_windows(target) ? AR_COFF : AR_GNU;
    bool darwin = format == AR_DARWIN;
    Arena arena = {0};
    Buffer out = {0}, names = {0};
    ArchiveSymbols symbols = {0}, sorted = {0};
    uint32_t index, *offsets;
    size_t *name_offsets;
    uint64_t first_size, second_size = 0, strings_size, position;
    const char *error = NULL;

    if (format == AR_COFF && count > UINT16_MAX) return "too many COFF archive members";
    offsets = arena_alloc(&arena, (size_t)count * sizeof *offsets);
    name_offsets = arena_alloc(&arena, (size_t)count * sizeof *name_offsets);
    for (index = 0; index < count; index++) {
        size_t name_length = strlen(members[index].name);
        error = index_member(&symbols, &arena, format, target, &members[index], index);
        if (error) goto done;
        name_offsets[index] = SIZE_MAX;
        if (!darwin && name_length > 15) {
            name_offsets[index] = names.length;
            buffer_put(&names, members[index].name, name_length);
            if (format == AR_COFF) buffer_put(&names, "\0", 1);
            else buffer_put(&names, "/\n", 2);
        }
    }

    strings_size = symbol_strings_size(&symbols);
    first_size = darwin ? round_up(8 + 8 * (uint64_t)symbols.length + strings_size, 8) :
                          round_up(4 + 4 * (uint64_t)symbols.length + strings_size, 2);
    if (format == AR_COFF) {
        if (symbols.length) {
            size_t bytes = (size_t)symbols.length * sizeof *sorted.data;
            sorted.data = arena_alloc(&arena, bytes);
            memcpy(sorted.data, symbols.data, bytes);
            qsort(sorted.data, symbols.length, sizeof *sorted.data, compare_archive_symbols);
            for (index = 0; index < symbols.length; index++) {
                ArchiveSymbol symbol = sorted.data[index];
                if (!sorted.length || strcmp(sorted.data[sorted.length - 1].name, symbol.name))
                    sorted.data[sorted.length++] = symbol;
            }
        }
        second_size = round_up(8 + 4 * (uint64_t)count + 2 * (uint64_t)sorted.length + symbol_strings_size(&sorted), 2);
    }

    position = sizeof AR_MAGIC - 1 + AR_HEADER_SIZE + first_size;
    if (darwin) position += darwin_name_size(sizeof "__.SYMDEF" - 1);
    if (format == AR_COFF) position += AR_HEADER_SIZE + second_size;
    if (names.length) position += AR_HEADER_SIZE + round_up(names.length, 2);
    for (index = 0; index < count && position <= UINT32_MAX; index++) {
        uint64_t size = members[index].length;
        if (size > UINT32_MAX) { position = UINT64_MAX; break; }
        offsets[index] = (uint32_t)position;
        if (darwin) size = darwin_name_size(strlen(members[index].name)) + round_up(size, 8);
        position += AR_HEADER_SIZE + round_up(size, 2);
    }
    if (position > UINT32_MAX || position > SIZE_MAX / 2) {
        error = "archive is too large for 32-bit member offsets or this host";
        goto done;
    }

    buffer_put(&out, AR_MAGIC, sizeof AR_MAGIC - 1);
    write_archive_index(&out, &symbols, offsets, darwin, first_size, strings_size);
    if (format == AR_COFF) write_coff_index(&out, &sorted, offsets, count, second_size);
    if (names.length) {
        write_member_header(&out, "//", names.length);
        buffer_put(&out, names.data, names.length);
        if (names.length % 2) buffer_put(&out, "\n", 1);
    }
    for (index = 0; index < count; index++) {
        const ArchiveMember *member = &members[index];
        unsigned alignment = darwin ? 8 : 2;
        size_t padded = (size_t)round_up(member->length, alignment);
        if (darwin) {
            write_darwin_header(&out, member->name, padded);
        } else {
            char field[17];
            if (name_offsets[index] == SIZE_MAX) snprintf(field, sizeof field, "%s/", member->name);
            else snprintf(field, sizeof field, "/%u", (unsigned)name_offsets[index]);
            write_member_header(&out, field, member->length);
        }
        if (member->length) buffer_put(&out, member->data, member->length);
        buffer_put(&out, "\n\n\n\n\n\n\n", padded - member->length);
    }
    *data = out.data;
    *length = out.length;

done:
    free(names.data);
    arena_free(&arena);
    return error;
}
