/* Arena, hash table, text buffer and 128-bit integers. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ir.h"

#define ARENA_CHUNK_SIZE 65536

struct ArenaChunk {
    ArenaChunk *next;
    size_t used;
    size_t capacity;
    size_t padding; /* keeps the data after the header aligned to 16 */
};

static void *check_allocation(void *pointer) {
    if (!pointer) {
        fputs("out of memory\n", stderr);
        abort();
    }
    return pointer;
}

void *arena_alloc(Arena *arena, size_t size) {
    ArenaChunk *chunk = arena->head;
    void *pointer;
    if (size > SIZE_MAX - sizeof *chunk - 15) check_allocation(NULL);
    size = (size + 15) & ~(size_t)15;
    if (!chunk || chunk->capacity - chunk->used < size) {
        size_t capacity = size > ARENA_CHUNK_SIZE ? size : ARENA_CHUNK_SIZE;
        chunk = check_allocation(malloc(sizeof *chunk + capacity));
        chunk->used = 0;
        chunk->capacity = capacity;
        chunk->next = arena->head;
        arena->head = chunk;
    }
    pointer = (char *)(chunk + 1) + chunk->used;
    chunk->used += size;
    memset(pointer, 0, size);
    return pointer;
}

void *arena_array(Arena *arena, size_t count, size_t element_size) {
    if (count && element_size > SIZE_MAX / count) check_allocation(NULL);
    return count ? arena_alloc(arena, count * element_size) : NULL;
}

/* Makes room for one more element. The old copy stays in the arena:
 * capacity doubles, so the waste is at most twofold. */
void *arena_grow(Arena *arena, void *data, uint32_t length, uint32_t *capacity,
                 size_t element_size) {
    uint32_t new_capacity;
    void *grown;
    if (length < *capacity) return data;
    new_capacity = *capacity ? *capacity * 2 : VECTOR_INITIAL_CAPACITY;
    if (new_capacity <= *capacity) check_allocation(NULL);
    grown = arena_array(arena, new_capacity, element_size);
    if (length) memcpy(grown, data, (size_t)length * element_size);
    *capacity = new_capacity;
    return grown;
}

char *arena_strndup(Arena *arena, const char *text, size_t length) {
    if (length == SIZE_MAX) check_allocation(NULL);
    char *copy = arena_alloc(arena, length + 1);
    if (length) memcpy(copy, text, length);
    return copy;
}

char *arena_concat(Arena *arena, const char *first, const char *second) {
    size_t prefix = strlen(first), suffix = strlen(second);
    if (suffix >= SIZE_MAX - prefix) check_allocation(NULL);
    char *result = arena_alloc(arena, prefix + suffix + 1);
    memcpy(result, first, prefix);
    memcpy(result + prefix, second, suffix + 1);
    return result;
}

char *arena_printf(Arena *arena, const char *format, ...) {
    char local[128];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(local, sizeof local, format, arguments);
    va_end(arguments);
    if (length < 0) return arena_strndup(arena, "", 0);
    if ((size_t)length < sizeof local) return arena_strndup(arena, local, (size_t)length);
    char *result = arena_alloc(arena, (size_t)length + 1);
    va_start(arguments, format);
    vsnprintf(result, (size_t)length + 1, format, arguments);
    va_end(arguments);
    return result;
}

void arena_free(Arena *arena) {
    ArenaChunk *chunk = arena->head;
    while (chunk) {
        ArenaChunk *next = chunk->next;
        free(chunk);
        chunk = next;
    }
    arena->head = NULL;
}

static uint32_t hash_bytes(const char *text, size_t length) {
    uint32_t hash = 2166136261u; /* FNV-1a */
    size_t index;
    for (index = 0; index < length; index++) hash = (hash ^ (unsigned char)text[index]) * 16777619u;
    return hash;
}

static MapSlot *map_slot(MapSlot *slots, uint32_t capacity, const char *key, size_t length) {
    uint32_t index = hash_bytes(key, length) & (capacity - 1);
    while (slots[index].key &&
           (slots[index].length != length || memcmp(slots[index].key, key, length) != 0))
        index = (index + 1) & (capacity - 1);
    return &slots[index];
}

uint32_t map_get(const Map *map, const char *key, size_t length) {
    if (!map->capacity) return 0;
    return map_slot(map->slots, map->capacity, key, length)->value;
}

void map_reserve(Arena *arena, Map *map, uint32_t count) {
    uint32_t capacity = map->capacity;
    if (count <= capacity - capacity / 4) return;
    do {
        capacity = capacity ? capacity * 2 : MAP_INITIAL_CAPACITY;
        if (!capacity || sizeof(MapSlot) > SIZE_MAX / capacity) check_allocation(NULL);
    } while (count > capacity - capacity / 4);
    MapSlot *slots = arena_alloc(arena, (size_t)capacity * sizeof *slots);
    for (uint32_t index = 0; index < map->capacity; index++) {
        const MapSlot *old = &map->slots[index];
        if (old->key) *map_slot(slots, capacity, old->key, old->length) = *old;
    }
    map->slots = slots;
    map->capacity = capacity;
}

MapSlot *map_insert(Arena *arena, Map *map, const void *key, size_t length, Arena *storage) {
    map_reserve(arena, map, map->count + 1);
    MapSlot *slot = map_slot(map->slots, map->capacity, key, length);
    if (!slot->key) {
        map->count++;
        slot->length = (uint32_t)length;
        slot->key = storage ? arena_strndup(storage, key, length) : key;
    }
    return slot;
}

MapSlot *map_intern(Arena *arena, Map *map, const void *key, size_t length) {
    return map_insert(arena, map, key, length, arena);
}

MapSlot *map_name(Arena *arena, Map *map, const char *name) {
    return map_insert(arena, map, name, strlen(name), NULL);
}

void map_put(Arena *arena, Map *map, const char *key, size_t length, uint32_t value) {
    map_insert(arena, map, key, length, NULL)->value = value;
}

char *buffer_extend(Buffer *buffer, size_t length) {
    size_t start = buffer->length, required;
    if (length >= SIZE_MAX - start) check_allocation(NULL);
    required = start + length + 1;
    if (required > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 256;
        while (required > capacity) capacity = capacity > SIZE_MAX / 2 ? required : capacity * 2;
        buffer->data = check_allocation(realloc(buffer->data, capacity));
        buffer->capacity = capacity;
    }
    buffer->length += length;
    buffer->data[buffer->length] = 0;
    return buffer->data + start;
}

void buffer_put(Buffer *buffer, const void *bytes, size_t length) {
    char *start = buffer_extend(buffer, length);
    if (length) memcpy(start, bytes, length);
}

void buffer_zero(Buffer *buffer, size_t count) {
    if (count) memset(buffer_extend(buffer, count), 0, count);
}

void buffer_align(Buffer *buffer, size_t alignment) {
    size_t remainder = alignment ? buffer->length % alignment : 0;
    if (remainder) buffer_zero(buffer, alignment - remainder);
}

void buffer_string(Buffer *buffer, const char *text) { buffer_put(buffer, text, strlen(text)); }

void buffer_printf(Buffer *buffer, const char *format, ...) {
    /* Most assembly fragments fit in the unused tail on the first try. */
    char *tail = buffer_extend(buffer, 0);
    size_t space = buffer->capacity - buffer->length;
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(tail, space, format, arguments);
    va_end(arguments);
    if (length < 0) {
        *tail = 0;
    } else if ((size_t)length < space) {
        buffer->length += (size_t)length;
    } else {
        va_start(arguments, format);
        vsnprintf(buffer_extend(buffer, (size_t)length), (size_t)length + 1, format, arguments);
        va_end(arguments);
    }
}

/* ---------------- 128-bit integers ---------------- */

Int128 int128_negate(Int128 value) {
    Int128 result;
    result.low = ~value.low + 1;
    result.high = ~value.high + (result.low == 0);
    return result;
}

Int128 int128_subtract(Int128 left, Int128 right) {
    Int128 result;
    result.low = left.low - right.low;
    result.high = left.high - right.high - (left.low < right.low);
    return result;
}

Int128 int128_shift_right(Int128 value, uint32_t shift) {
    Int128 result = {0, 0};
    if (shift >= 128) return result;
    if (shift >= 64) {
        result.low = value.high >> (shift - 64);
        return result;
    }
    if (shift == 0) return value;
    result.low = value.low >> shift | value.high << (64 - shift);
    result.high = value.high >> shift;
    return result;
}

Int128 int128_truncate(Int128 value, uint32_t bits) {
    if (bits >= 128) return value;
    if (bits > 64)
        value.high = ir_truncate(value.high, bits - 64);
    else {
        value.high = 0;
        value.low = ir_truncate(value.low, bits);
    }
    return value;
}

int int128_compare(Int128 left, Int128 right) {
    if (left.high != right.high) return left.high < right.high ? -1 : 1;
    if (left.low != right.low) return left.low < right.low ? -1 : 1;
    return 0;
}

/* Whether a constant fits iN, either signed or unsigned. */
bool int128_fits(Int128 value, bool negative, uint32_t bits) {
    Int128 rest;
    if (bits >= 128) return true;
    if (negative) {
        /* -m fits if m - 1 < 2^(bits-1), and m - 1 == ~(-m) */
        Int128 complement;
        complement.low = ~value.low;
        complement.high = ~value.high;
        rest = int128_shift_right(complement, bits - 1);
    } else {
        rest = int128_shift_right(value, bits);
    }
    return rest.low == 0 && rest.high == 0;
}

void int128_print(Buffer *buffer, Int128 value, bool negative) {
    char digits[40]; /* 39 decimal digits and an optional minus sign. */
    char *start = digits + sizeof digits;
    if (negative) value = int128_negate(value);
    /* Once the quotient fits in one word, each digit needs only one division. */
    while (value.high) {
        uint64_t middle = (value.high % 10) << 32 | (value.low >> 32);
        uint64_t last = (middle % 10) << 32 | (uint32_t)value.low;
        value.high /= 10;
        value.low = (middle / 10) << 32 | (last / 10);
        *--start = (char)('0' + last % 10);
    }
    do {
        *--start = (char)('0' + value.low % 10);
        value.low /= 10;
    } while (value.low);
    if (negative) *--start = '-';
    buffer_put(buffer, start, (size_t)(digits + sizeof digits - start));
}
