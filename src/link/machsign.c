/* Ad hoc Mach-O code signatures. Hash each file page with SHA-256 (FIPS 180-4). */
#include <stdlib.h>
#include <string.h>

#include "object/macho.h"

enum {
    HASH_PAGE_SIZE = 4096,
    SHA256_BLOCK_SIZE = 64,
    SHA256_SIZE = 32,
    SUPERBLOB_HEADER_SIZE = 20,
    CODE_DIRECTORY_SIZE = 88
};

static void put_be(char *output, uint64_t value, unsigned width) {
    while (width) {
        output[--width] = (char)(uint8_t)value;
        value >>= 8;
    }
}

static uint32_t rotr(uint32_t value, unsigned bits) {
    return value >> bits | value << (32 - bits);
}

static void sha256_block(uint32_t state[8], const uint8_t bytes[SHA256_BLOCK_SIZE]) {
    static const uint32_t round_keys[] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t words[64];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    unsigned index;
    for (index = 0; index < 16; index++) {
        const uint8_t *word = bytes + 4 * index;
        words[index] = (uint32_t)word[0] << 24 | (uint32_t)word[1] << 16 | (uint32_t)word[2] << 8 | word[3];
    }
    for (; index < 64; index++) {
        uint32_t left = words[index - 15], right = words[index - 2];
        uint32_t sigma0 = rotr(left, 7) ^ rotr(left, 18) ^ (left >> 3);
        uint32_t sigma1 = rotr(right, 17) ^ rotr(right, 19) ^ (right >> 10);
        words[index] = words[index - 16] + sigma0 + words[index - 7] + sigma1;
    }
    for (index = 0; index < 64; index++) {
        uint32_t sigma1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t choose = (e & f) ^ (~e & g);
        uint32_t sigma0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t first = h + sigma1 + choose + round_keys[index] + words[index];
        uint32_t second = sigma0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

static void sha256(const uint8_t *bytes, size_t length, char *hash) {
    uint32_t state[] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au, 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint8_t last[SHA256_BLOCK_SIZE] = {0};
    size_t index, remaining = length % SHA256_BLOCK_SIZE;
    for (index = 0; index < length - remaining; index += SHA256_BLOCK_SIZE)
        sha256_block(state, bytes + index);
    memcpy(last, bytes + index, remaining);
    last[remaining] = 0x80;
    if (remaining >= SHA256_BLOCK_SIZE - 8) {
        sha256_block(state, last);
        memset(last, 0, sizeof last);
    }
    put_be((char *)last + SHA256_BLOCK_SIZE - 8, (uint64_t)length * 8, 8);
    sha256_block(state, last);
    for (index = 0; index < sizeof state / sizeof *state; index++)
        put_be(hash + index * 4, state[index], 4);
}

static const char identifier[] = "lcb";

uint64_t macho_signature_size(uint64_t image_size) {
    uint64_t pages = round_up(image_size, HASH_PAGE_SIZE) / HASH_PAGE_SIZE;
    return round_up(SUPERBLOB_HEADER_SIZE + CODE_DIRECTORY_SIZE + sizeof identifier + pages * SHA256_SIZE, 16);
}

void macho_sign(Buffer *image, uint64_t text_size, bool executable) {
    size_t size = (size_t)macho_signature_size(image->length);
    size_t pages = (size_t)(round_up(image->length, HASH_PAGE_SIZE) / HASH_PAGE_SIZE);
    char *blob = calloc(size, 1), *directory, *hashes;
    size_t page;
    if (!blob) abort();
    put_be(blob, 0xfade0cc0, 4); /* CSMAGIC_EMBEDDED_SIGNATURE */
    put_be(blob + 4, size, 4);
    put_be(blob + 8, 1, 4);
    put_be(blob + 16, SUPERBLOB_HEADER_SIZE, 4);

    directory = blob + SUPERBLOB_HEADER_SIZE;
    put_be(directory, 0xfade0c02, 4); /* CSMAGIC_CODEDIRECTORY */
    put_be(directory + 4, size - SUPERBLOB_HEADER_SIZE, 4);
    put_be(directory + 8, 0x20400, 4); /* CS_SUPPORTSEXECSEG */
    put_be(directory + 12, 0x20002, 4); /* CS_LINKER_SIGNED | CS_ADHOC */
    put_be(directory + 16, CODE_DIRECTORY_SIZE + sizeof identifier, 4);
    put_be(directory + 20, CODE_DIRECTORY_SIZE, 4);
    put_be(directory + 28, pages, 4);
    put_be(directory + 32, image->length, 4);
    directory[36] = SHA256_SIZE;
    directory[37] = 2; /* SHA-256 */
    directory[39] = 12; /* log2(HASH_PAGE_SIZE) */
    put_be(directory + 72, text_size, 8);
    put_be(directory + 80, executable ? 1 : 0, 8); /* CS_EXECSEG_MAIN_BINARY */
    memcpy(directory + CODE_DIRECTORY_SIZE, identifier, sizeof identifier);
    hashes = directory + CODE_DIRECTORY_SIZE + sizeof identifier;
    for (page = 0; page < pages; page++) {
        size_t start = page * HASH_PAGE_SIZE;
        size_t length = image->length - start;
        if (length > HASH_PAGE_SIZE) length = HASH_PAGE_SIZE;
        sha256((const uint8_t *)image->data + start, length, hashes + page * SHA256_SIZE);
    }
    buffer_put(image, blob, size);
    free(blob);
}
