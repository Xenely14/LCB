#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

typedef uint64_t Kernel(const void *input, const void *extra);
extern Kernel c_sieve, c_mandelbrot, c_search, c_chase, c_integer;
extern Kernel ir_sieve, ir_mandelbrot, ir_search, ir_chase, ir_integer;

enum { SEARCH_SIZE = 131072, QUERIES = 32768, CHAIN_SIZE = 262144, SAMPLES = 9 };

typedef struct {
    const char *name;
    Kernel *kernel[2];
    const void *input, *extra;
    uint64_t expected;
    unsigned repeats;
} Benchmark;

static int32_t sorted[SEARCH_SIZE], keys[QUERIES];
static uint32_t links[CHAIN_SIZE], permutation[CHAIN_SIZE];
static uint32_t random_state = 271828;
static const uint64_t seed = 7461841;

static uint32_t random_word(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static uint64_t setup(void) {
    uint64_t expected = 0;
    uint32_t index;
    for (index = 0; index < SEARCH_SIZE; index++) sorted[index] = (int32_t)index * 4;
    for (index = 0; index < QUERIES; index++) {
        uint32_t answer;
        keys[index] = (int32_t)(random_word() % (4 * SEARCH_SIZE + 9)) - 1;
        answer = (uint32_t)(keys[index] + 3) / 4;
        expected += answer < SEARCH_SIZE ? answer : SEARCH_SIZE;
    }
    for (index = 0; index < CHAIN_SIZE; index++) permutation[index] = index;
    for (index = CHAIN_SIZE - 1; index > 1; index--) {
        uint32_t other = 1 + random_word() % index;
        uint32_t temp = permutation[index];
        permutation[index] = permutation[other];
        permutation[other] = temp;
    }
    for (index = 0; index < CHAIN_SIZE; index++)
        links[permutation[index]] = permutation[(index + 1) % CHAIN_SIZE];
    return expected;
}

static double milliseconds(void) {
#ifdef _WIN32
    LARGE_INTEGER tick, frequency;
    if (!QueryPerformanceFrequency(&frequency) || !QueryPerformanceCounter(&tick)) abort();
    return (double)tick.QuadPart * 1000 / (double)frequency.QuadPart;
#else
    struct timespec tick;
    if (clock_gettime(CLOCK_MONOTONIC, &tick)) abort();
    return (double)tick.tv_sec * 1000 + (double)tick.tv_nsec / 1000000;
#endif
}

static int measure(const Benchmark *benchmark, unsigned variant, unsigned repeats, int report) {
    uint64_t checksum = 0;
    double start = milliseconds();
    for (unsigned index = 0; index < repeats; index++)
        checksum += benchmark->kernel[variant](benchmark->input, benchmark->extra);
    double elapsed = milliseconds() - start;
    if (checksum != benchmark->expected * repeats) {
        fprintf(stderr, "%s (%s) checksum was %" PRIu64 ", expected %" PRIu64 "\n",
                benchmark->name, variant ? "LCB" : "Clang", checksum, benchmark->expected * repeats);
        return 0;
    }
    if (report) printf("%s,%s,%.6f\n", benchmark->name, variant ? "lcb" : "clang", elapsed);
    return 1;
}

int main(void) {
    uint64_t queries = setup();
    const Benchmark suite[] = {
        {"sieve", {c_sieve, ir_sieve}, NULL, NULL, 148933, 30},
        {"mandelbrot", {c_mandelbrot, ir_mandelbrot}, NULL, NULL, 3084600, 16},
        {"binary-search", {c_search, ir_search}, sorted, keys, queries, 32},
        {"pointer-chase", {c_chase, ir_chase}, links, NULL, (uint64_t)CHAIN_SIZE * (CHAIN_SIZE - 1), 8},
        {"integer-recurrence", {c_integer, ir_integer}, &seed, NULL, UINT64_C(10664783270820305420), 48},
    };
    const unsigned count = sizeof suite / sizeof *suite;
    for (unsigned sample = 0; sample <= SAMPLES; sample++) {
        for (unsigned item = 0; item < count; item++) {
            const Benchmark *benchmark = &suite[sample % 2 ? count - 1 - item : item];
            unsigned first = (sample + item) % 2;
            unsigned repeats = sample ? benchmark->repeats : 2;
            if (!measure(benchmark, first, repeats, sample != 0) ||
                !measure(benchmark, first ^ 1, repeats, sample != 0)) return 1;
        }
    }
    return 0;
}
