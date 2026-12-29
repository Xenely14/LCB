#include <stdarg.h>
#include <stdint.h>

struct StackWord { uint16_t value; };

extern int64_t ir_stack(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                        int8_t, int8_t, struct StackWord, uint16_t, uint64_t);
extern __int128 ir_pair(uint64_t, __int128, uint64_t);
extern int64_t ir_cursor(va_list);
extern int64_t ir_call_apple(void);
extern int64_t ir_check_closure(int64_t);

int64_t c_stack(int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g, int64_t h,
                int8_t first, int8_t second, struct StackWord word, uint16_t third, uint64_t last) {
    return a + b + c + d + e + f + g + h + first * 10000 + second * 100 + word.value + third + (int64_t)last;
}

__int128 c_pair(uint64_t a, __int128 pair, uint64_t b) {
    return pair + ((__int128)a << 64) + b;
}

int64_t c_cursor(va_list list) {
    int number = va_arg(list, int);
    double real = va_arg(list, double);
    return number + (int64_t)real * 100;
}

static int64_t pass_cursor(int marker, ...) {
    va_list list;
    va_start(list, marker);
    int64_t result = ir_cursor(list);
    va_end(list);
    return result;
}

int main(void) {
    __int128 pair = ((__int128)7 << 64) + 32;
    if (ir_stack(1, 2, 3, 4, 5, 6, 7, 8, -4, 3, (struct StackWord){4}, 1036, 9) != -38615) return 1;
    if (ir_pair(3, pair, 11) != (((__int128)10 << 64) + 43)) return 2;
    if (pass_cursor(77, 43, 2.5) != 243) return 3;
    if (ir_call_apple() != -38615) return 4;
    if (ir_check_closure(11) != 43 || ir_check_closure(-32) != 0) return 5;
    return 0;
}
