#include <stdarg.h>
#include <stdint.h>

struct Mixed {
    int64_t count;
    double real;
};

extern int64_t ir_counter;
extern struct Mixed ir_transform(struct Mixed, int64_t);
extern int64_t ir_sum_args(int64_t, ...);

int64_t host_bias = 13;

struct Mixed host_mix(struct Mixed value, int64_t extra) {
    value.count += extra + host_bias;
    value.real *= 2;
    return value;
}

int64_t host_score(int marker, ...) {
    va_list arguments;
    va_start(arguments, marker);
    int64_t count = va_arg(arguments, int64_t);
    double real = va_arg(arguments, double);
    va_end(arguments);
    return marker + count + (int64_t)real;
}

int main(void) {
    if (ir_counter || (uintptr_t)&ir_counter % 32) return 1;
    for (int64_t index = 0; index < 64; index++) {
        host_bias = 13 + index;
        struct Mixed mixed = ir_transform((struct Mixed){3, 5.25}, index);
        if (mixed.count != 16 + 2 * index || mixed.real != 10.5) return 2;
        if (ir_counter != 50 + 3 * index) return 3;
        if (ir_sum_args(index, (int64_t)1, 5.75, (int64_t)2, (int64_t)3,
                        (int64_t)4, (int64_t)5, (int64_t)6) != index + 26) return 4;
    }
    return 0;
}
