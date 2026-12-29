/* Reproduce the original demo seeds without storing points or recorded frames.
 * MT19937 with a single-word key. Each executable initializes one scene. */
#ifndef SCENE_RANDOM_H
#define SCENE_RANDOM_H

#include <stdint.h>

enum { WORDS = 624 };
static uint32_t state[WORDS];
static unsigned cursor;

static void seed(uint32_t key) {
    state[0] = 19650218;
    for (unsigned i = 1; i < WORDS; i++) {
        uint32_t prev = state[i - 1];
        state[i] = 1812433253u * (prev ^ (prev >> 30)) + i;
    }
    unsigned i = 1;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t factor = pass ? 1566083941u : 1664525u;
        for (int n = WORDS - pass; n > 0; n--) {
            uint32_t prev = state[i - 1];
            state[i] ^= factor * (prev ^ (prev >> 30));
            state[i] += pass ? 0u - i : key;
            if (++i == WORDS) {
                state[0] = state[WORDS - 1];
                i = 1;
            }
        }
    }
    state[0] = 0x80000000u;
    cursor = 0;
}

static uint32_t word(void) {
    unsigned i = cursor;
    cursor = (cursor + 1) % WORDS;
    uint32_t pair = (state[i] & 0x80000000u) | (state[cursor] & 0x7fffffffu);
    uint32_t x = state[(i + 397) % WORDS] ^ (pair >> 1);
    if (pair & 1) x ^= 0x9908b0dfu;
    state[i] = x;
    x ^= x >> 11;
    x ^= (x << 7) & 0x9d2c5680u;
    x ^= (x << 15) & 0xefc60000u;
    return x ^ (x >> 18);
}
#endif
