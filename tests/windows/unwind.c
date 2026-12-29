/* Unwind tables: an exception raised below a generated function must reach the
 * handler above it, with the registers of the caller intact. Needs MSVC for
 * __try; build.ps1 -Test -Msvc runs it. */
#include <stdint.h>
#ifndef TEST_PE_LINKER
#include <stdio.h>
#endif
#include <windows.h>

#define ROUNDS 100

int64_t busy_frame(int64_t seed, double real, size_t count);
void raise_exception(void);

static int raising;
static volatile int64_t input = 1000;
static volatile int64_t *volatile input_address = &input;

#ifdef TEST_PE_LINKER
int _fltused = 0x9875;

void *memset(void *destination, int value, size_t length) {
    volatile unsigned char *cursor = destination;
    while (length--) *cursor++ = (unsigned char)value;
    return destination;
}
#endif

void raise_exception(void) {
    if (raising) RaiseException(0xE0000001, 0, 0, NULL);
}

static void (*volatile callback)(void) = raise_exception;

static int check_unwind(void) {
    /* kept in preserved registers across the calls */
    int64_t first = *input_address, second = input * 3, third = input * 5, fourth = input * 7;
    double quarter = (double)input / 4, eighth = (double)input / 8;
    int caught = 0, round;
    int64_t result = busy_frame(1, 0.5, 4);

    raising = 1;
    for (round = 0; round < ROUNDS; round++) {
        __try {
            busy_frame(round, 0.5, 16 + (size_t)round);
        } __except (GetExceptionCode() == 0xE0000001 ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            caught++;
        }
    }
    if (callback != raise_exception || input_address != &input ||
        result != 42 || caught != ROUNDS || first + second + third + fourth != 16000 ||
        quarter != 250 || eighth != 125) {
#ifndef TEST_PE_LINKER
        printf("unwind: FAILED, result %lld, caught %d\n", (long long)result, caught);
#endif
        return 1;
    }
#ifndef TEST_PE_LINKER
    printf("unwind: ok\n");
#endif
    return 0;
}

#ifdef TEST_PE_LINKER
void start(void) {
    ExitProcess((unsigned)check_unwind());
}
#else
int main(void) {
    return check_unwind();
}
#endif
