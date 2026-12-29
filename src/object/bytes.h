/* Unaligned little-endian fields shared by the object formats and linkers. */
#ifndef OBJECT_BYTES_H
#define OBJECT_BYTES_H

#include <string.h>

#include "ir/ir.h"

static inline bool bytes_fit(uint64_t length, uint64_t offset, uint64_t size) {
    return offset <= length && size <= length - offset;
}

static inline bool fits_signed_field(uint64_t value, unsigned bits) {
    uint64_t limit = UINT64_C(1) << (bits - 1);
    return value < limit || value >= 0 - limit;
}

static inline uint16_t read_u16(const void *source) {
    const uint8_t *bytes = source;
    return (uint16_t)(bytes[0] | (uint16_t)bytes[1] << 8);
}

static inline uint32_t read_u32(const void *source) {
    const uint8_t *bytes = source;
    return read_u16(bytes) | (uint32_t)read_u16(bytes + 2) << 16;
}

static inline uint64_t read_u64(const void *source) {
    const uint8_t *bytes = source;
    return read_u32(bytes) | (uint64_t)read_u32(bytes + 4) << 32;
}

static inline void put_word(void *destination, uint64_t value, unsigned width) {
    uint8_t *bytes = destination;
    unsigned index;
    for (index = 0; index < width; index++) bytes[index] = (uint8_t)(value >> (index * 8));
}

static inline void put_u16(void *p, uint16_t value) { put_word(p, value, 2); }
static inline void put_u32(void *p, uint32_t value) { put_word(p, value, 4); }
static inline void put_u64(void *p, uint64_t value) { put_word(p, value, 8); }

static inline void write_u16_at(Buffer *buffer, size_t offset, uint16_t value) {
    put_u16(buffer->data + offset, value);
}

static inline void write_u32_at(Buffer *buffer, size_t offset, uint32_t value) {
    put_u32(buffer->data + offset, value);
}

static inline void write_u64_at(Buffer *buffer, size_t offset, uint64_t value) {
    put_u64(buffer->data + offset, value);
}

static inline void buffer_word(Buffer *buffer, uint64_t value, unsigned width) {
    put_word(buffer_extend(buffer, width), value, width);
}

static inline void buffer_u8(Buffer *buffer, uint8_t value) { buffer_word(buffer, value, 1); }
static inline void buffer_u16(Buffer *buffer, uint16_t value) { buffer_word(buffer, value, 2); }
static inline void buffer_u32(Buffer *buffer, uint32_t value) { buffer_word(buffer, value, 4); }
static inline void buffer_u64(Buffer *buffer, uint64_t value) { buffer_word(buffer, value, 8); }

static inline uint32_t strings_add(Buffer *table, const char *text) {
    uint32_t offset = (uint32_t)table->length;
    buffer_put(table, text, strlen(text) + 1);
    return offset;
}

#endif
