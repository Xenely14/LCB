/* Read the scalar fields and flow lists used by TAPI v4 SDK stubs. */
#include <ctype.h>
#include <string.h>

#include "shared.h"

typedef struct {
    const char *start, *end;
} TbdSpan;

typedef VECTOR(TbdSpan) TbdList;

typedef struct {
    const char *cursor, *end;
    Arena *arena;
    TbdList items;
    bool arm64;
} TbdInput;

typedef struct {
    SharedLibrary library;
    VECTOR(const char *) reexports;
    bool have_targets, macos, visited;
} TbdDocument;

typedef struct {
    uint32_t first_symbol, first_library;
    bool active, have_targets, macos;
} TbdGroup;

typedef enum { TBD_SKIP, TBD_EXPORTS, TBD_LIBRARIES } TbdSection;

static bool equal(TbdSpan value, const char *name) {
    size_t length = strlen(name);
    return (size_t)(value.end - value.start) == length && !memcmp(value.start, name, length);
}

static const char *skip_space(const char *cursor, const char *end) {
    while (cursor < end && isspace((unsigned char)*cursor)) cursor++;
    return cursor;
}

static TbdSpan read_line(TbdInput *input) {
    const char *start = input->cursor;
    const char *end = memchr(start, '\n', (size_t)(input->end - start));
    input->cursor = end ? end + 1 : input->end;
    return (TbdSpan){start, end ? end : input->end};
}

static bool read_key(TbdSpan line, TbdSpan *name, TbdSpan *value) {
    const char *colon = memchr(line.start, ':', (size_t)(line.end - line.start));
    if (!colon) return false;
    *name = (TbdSpan){line.start, colon};
    while (name->end > name->start && isspace((unsigned char)name->end[-1])) name->end--;
    *value = (TbdSpan){skip_space(colon + 1, line.end), line.end};
    return true;
}

static bool scalar(const char **cursor, const char *end, TbdSpan *item) {
    const char *start = *cursor, *finish = start;
    if (start == end) return false;
    if (*start == '\'' || *start == '"') {
        finish = memchr(start + 1, *start, (size_t)(end - start - 1));
        if (!finish || memchr(start + 1, '\n', (size_t)(finish - start - 1)) ||
            (*start == '"' && memchr(start + 1, '\\', (size_t)(finish - start - 1)))) return false;
        *cursor = finish + 1;
        start++;
    } else {
        while (finish < end && !isspace((unsigned char)*finish) && !strchr(",]#[{", *finish)) finish++;
        *cursor = finish;
    }
    *item = (TbdSpan){start, finish};
    return finish > start && !memchr(start, 0, (size_t)(finish - start));
}

static bool read_scalar(TbdSpan value, TbdSpan *item) {
    const char *cursor = value.start;
    if (!scalar(&cursor, value.end, item)) return false;
    cursor = skip_space(cursor, value.end);
    return cursor == value.end || *cursor == '#';
}

static const char *list_space(const char *cursor, const char *end) {
    cursor = skip_space(cursor, end);
    while (cursor < end && *cursor == '#') {
        const char *newline = memchr(cursor, '\n', (size_t)(end - cursor));
        if (!newline) return end;
        cursor = skip_space(newline + 1, end);
    }
    return cursor;
}

static bool read_list(TbdInput *input, TbdSpan value) {
    const char *cursor = value.start;
    input->items.length = 0;
    if (cursor == value.end || *cursor++ != '[') return false;
    cursor = list_space(cursor, input->end);
    while (cursor < input->end && *cursor != ']') {
        TbdSpan item;
        if (!scalar(&cursor, input->end, &item)) return false;
        VECTOR_PUSH(input->arena, input->items, item);
        cursor = list_space(cursor, input->end);
        if (cursor == input->end || *cursor == ']') break;
        if (*cursor++ != ',') return false;
        cursor = list_space(cursor, input->end);
    }
    if (cursor == input->end) return false;
    input->cursor = cursor + 1;
    value = read_line(input);
    cursor = skip_space(value.start, value.end);
    return cursor == value.end || *cursor == '#';
}

/* A text stub describes imports by CPU family. Some Darwin SDKs list
 * libSystem for arm64e only. This does not change the Mach-O object ABI. */
static bool macos_target(const TbdInput *input) {
    const char *target = input->arm64 ? "arm64-macos" : "x86_64-macos";
    for (uint32_t index = 0; index < input->items.length; index++) {
        TbdSpan item = input->items.data[index];
        if (equal(item, target) || (input->arm64 && equal(item, "arm64e-macos"))) return true;
    }
    return false;
}

static bool version(TbdSpan value, uint32_t *encoded) {
    TbdSpan item;
    uint32_t parts[3] = {0}, index;
    const char *cursor;
    if (!read_scalar(value, &item)) return false;
    cursor = item.start;
    for (index = 0; index < 3; index++) {
        uint32_t limit = index ? 255u : 65535u;
        if (cursor == item.end || !isdigit((unsigned char)*cursor)) return false;
        do {
            parts[index] = parts[index] * 10 + (uint32_t)(*cursor++ - '0');
            if (parts[index] > limit) return false;
        } while (cursor < item.end && isdigit((unsigned char)*cursor));
        if (cursor == item.end) break;
        if (index == 2 || *cursor++ != '.') return false;
    }
    *encoded = parts[0] << 16 | parts[1] << 8 | parts[2];
    return true;
}

/* YAML fields may precede the target list. Append to the document as
 * we parse and discard just this group's entries if its target differs. */
static bool finish_group(TbdDocument *document, TbdGroup *group) {
    if (group->active && !group->have_targets) return false;
    if (group->active && !group->macos) {
        document->library.symbols.length = group->first_symbol;
        document->reexports.length = group->first_library;
    }
    *group = (TbdGroup){.first_symbol = document->library.symbols.length,
                        .first_library = document->reexports.length};
    return true;
}

static bool read_group_field(TbdInput *input, TbdDocument *document, TbdGroup *group,
                             TbdSection section, TbdSpan line) {
    TbdSpan name, value;
    bool targets, libraries, weak, symbols;
    if (!group->active || !read_key(line, &name, &value)) return false;
    targets = equal(name, "targets");
    libraries = section == TBD_LIBRARIES && equal(name, "libraries");
    weak = equal(name, "weak-symbols");
    symbols = section == TBD_EXPORTS && (weak || equal(name, "symbols") || equal(name, "thread-local-symbols"));
    if ((targets || libraries || symbols || (value.start < value.end && *value.start == '[')) &&
        !read_list(input, value)) return false;
    if (targets) {
        if (group->have_targets) return false;
        group->have_targets = true;
        group->macos = macos_target(input);
    } else if ((libraries || symbols) && (!group->have_targets || group->macos)) {
        for (uint32_t index = 0; index < input->items.length; index++) {
            TbdSpan item = input->items.data[index];
            size_t length = (size_t)(item.end - item.start);
            if (symbols && length >= 4 && !memcmp(item.start, "$ld$", 4)) continue;
            const char *text = arena_strndup(input->arena, item.start, length);
            if (libraries) VECTOR_PUSH(input->arena, document->reexports, text);
            else {
                SharedSymbol symbol = {.name = text, .weak = weak};
                VECTOR_PUSH(input->arena, document->library.symbols, symbol);
            }
        }
    }
    return true;
}

static const char *read_document(TbdInput *input, TbdDocument *document) {
    TbdSection section = TBD_SKIP;
    TbdGroup group = {0};
    bool supported = false;
    document->library.current_version = document->library.compatibility_version = 0x10000;
    while (input->cursor < input->end) {
        const char *next = input->cursor;
        TbdSpan line = read_line(input), field, value, item;
        line.start = skip_space(line.start, line.end);
        if (line.start == line.end || *line.start == '#') continue;
        if (line.start != next) {
            if (section == TBD_SKIP) continue;
            if (*line.start == '-' && (line.start + 1 == line.end || isspace((unsigned char)line.start[1]))) {
                if (!finish_group(document, &group)) return "TAPI v4 group is missing targets";
                line.start = skip_space(line.start + 1, line.end);
                group.active = true;
                if (line.start == line.end) continue;
            }
            if (!read_group_field(input, document, &group, section, line)) return "invalid TAPI v4 export list";
            continue;
        }
        if ((size_t)(line.end - line.start) >= 3 && !memcmp(line.start, "---", 3)) {
            input->cursor = next;
            break;
        }
        if (read_scalar(line, &item) && equal(item, "...")) break;
        if (!finish_group(document, &group)) return "TAPI v4 group is missing targets";
        section = TBD_SKIP;
        if (!read_key(line, &field, &value)) return "invalid TAPI v4 field";
        if (equal(field, "tbd-version")) {
            if (!read_scalar(value, &item) || !equal(item, "4")) return "only TAPI v4 stubs are supported";
            supported = true;
        } else if (equal(field, "targets")) {
            if (document->have_targets || !read_list(input, value)) return "invalid TAPI v4 target list";
            document->macos = macos_target(input);
            document->have_targets = true;
        } else if (equal(field, "install-name")) {
            if (document->library.soname || !read_scalar(value, &item)) return "invalid TAPI v4 install name";
            document->library.soname = arena_strndup(input->arena, item.start, (size_t)(item.end - item.start));
        } else if (equal(field, "current-version")) {
            if (!version(value, &document->library.current_version)) return "invalid TAPI v4 current version";
        } else if (equal(field, "compatibility-version")) {
            if (!version(value, &document->library.compatibility_version)) return "invalid TAPI v4 compatibility version";
        } else if (equal(field, "exports") || equal(field, "reexports") || equal(field, "reexported-libraries")) {
            if (value.start < value.end && *value.start != '#' &&
                (!read_list(input, value) || input->items.length)) return "invalid TAPI v4 export group";
            section = equal(field, "reexported-libraries") ? TBD_LIBRARIES : TBD_EXPORTS;
        }
    }
    if (!finish_group(document, &group)) return "TAPI v4 group is missing targets";
    if (!supported || !document->library.soname || !document->have_targets)
        return "TAPI v4 stub is missing its version, install name or targets";
    return NULL;
}

const char *macho_tbd_read(SharedLibrary *library, Arena *arena, const char *data, size_t length, bool arm64) {
    TbdInput input = {.cursor = data, .end = data + length, .arena = arena, .arm64 = arm64};
    VECTOR(TbdDocument) documents = {0};
    VECTOR(uint32_t) pending = {0};
    Map names = {0};
    uint32_t index;

    while (input.cursor < input.end) {
        TbdDocument document = {0};
        TbdSpan line = read_line(&input), marker;
        const char *error;
        line.start = skip_space(line.start, line.end);
        if (line.start == line.end || *line.start == '#') continue;
        if (!scalar(&line.start, line.end, &marker) || !equal(marker, "---")) return "expected a TAPI v4 document";
        line.start = skip_space(line.start, line.end);
        if (line.start != line.end && *line.start != '#' &&
            (!read_scalar(line, &marker) || !equal(marker, "!tapi-tbd"))) return "only TAPI v4 stubs are supported";
        error = read_document(&input, &document);
        if (error) return error;
        if (document.macos) {
            const char *name = document.library.soname;
            if (map_get(&names, name, strlen(name))) return "duplicate TAPI v4 install name";
            map_put(arena, &names, name, strlen(name), documents.length + 1);
        }
        VECTOR_PUSH(arena, documents, document);
    }
    if (!documents.length || !documents.data[0].macos)
        return arm64 ? "TAPI v4 stub has no arm64-macos target" : "TAPI v4 stub has no x86_64-macos target";
    *library = documents.data[0].library;
    documents.data[0].visited = true;
    VECTOR_PUSH(arena, pending, 0);
    for (index = 0; index < pending.length; index++) {
        uint32_t current = pending.data[index], member;
        const TbdDocument *document = &documents.data[current];
        if (current) {
            for (member = 0; member < document->library.symbols.length; member++)
                VECTOR_PUSH(arena, library->symbols, document->library.symbols.data[member]);
        }
        for (member = 0; member < document->reexports.length; member++) {
            const char *name = document->reexports.data[member];
            uint32_t found = map_get(&names, name, strlen(name));
            if (!found || documents.data[found - 1].visited) continue;
            documents.data[found - 1].visited = true;
            VECTOR_PUSH(arena, pending, found - 1);
        }
    }
    return NULL;
}
