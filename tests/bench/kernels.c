#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { SIEVE_SIZE = 2000000, SEARCH_SIZE = 131072, QUERIES = 32768, CHAIN_SIZE = 262144 };

uint64_t c_sieve(const void *input, const void *extra) {
    static unsigned char marks[SIEVE_SIZE];
    uint64_t count = 0;
    (void)input;
    (void)extra;
    memset(marks, 0, sizeof marks);
    for (size_t prime = 2; prime * prime < SIEVE_SIZE; prime++)
        if (marks[prime] == 0)
            for (size_t multiple = prime * prime; multiple < SIEVE_SIZE; multiple += prime)
                marks[multiple] = 1;
    for (size_t index = 2; index < SIEVE_SIZE; index++)
        count += marks[index] == 0;
    return count;
}

uint64_t c_mandelbrot(const void *input, const void *extra) {
    uint64_t checksum = 0;
    (void)input;
    (void)extra;
    for (int row = 0; row < 384; row++) {
        double point_imaginary = (row - 192.0) * 0.0078125;
        for (int column = 0; column < 512; column++) {
            double point_real = (column - 256.0) * 0.0078125;
            double real = 0.0, imaginary = 0.0;
            unsigned steps = 0;
            for (;;) {
                double real_square = real * real, imaginary_square = imaginary * imaginary;
                if (!(real_square + imaginary_square <= 4.0 && steps < 96)) break;
                imaginary = (real + real) * imaginary + point_imaginary;
                real = real_square - imaginary_square + point_real;
                steps++;
            }
            checksum += steps;
        }
    }
    return checksum;
}

uint64_t c_search(const void *input, const void *extra) {
    const int32_t *sorted = input, *keys = extra;
    uint64_t checksum = 0;
    for (size_t index = 0; index < QUERIES; index++) {
        int32_t key = keys[index];
        uint32_t low = 0, high = SEARCH_SIZE;
        while (low < high) {
            uint32_t middle = (low + high) / 2;
            if (sorted[middle] < key)
                low = middle + 1;
            else
                high = middle;
        }
        checksum += low;
    }
    return checksum;
}

uint64_t c_chase(const void *input, const void *extra) {
    const uint32_t *links = input;
    uint32_t position = 0;
    uint64_t checksum = 0;
    (void)extra;
    for (unsigned step = 0; step < 2 * CHAIN_SIZE; step++) {
        position = links[position];
        checksum += position;
    }
    return checksum;
}

uint64_t c_integer(const void *input, const void *extra) {
    uint64_t value = *(const uint64_t *)input;
    (void)extra;
    for (unsigned step = 0; step < 1000000; step++) {
        value ^= value >> 17;
        value *= UINT64_C(7319936632422683443);
        value += UINT64_C(17932161);
    }
    return value;
}
