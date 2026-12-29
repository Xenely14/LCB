/* What an unoptimizing frontend tends to emit, for comparison with redundant.ir:
 * every local in its own memory slot, re-read at every use. A real C compiler
 * at -O2 cleans this up itself, so this file is for -O0 only. */
#include <stdio.h>

static long long sum_naive(long long n) {
    long long total = 0, i = 0;
    while (i < n) {
        long long a = total, b = i, c = i;
        long long step = b * c, zero = step * 0, same = step + zero;
        total = a + same;
        long long next = i + 1;
        i = next;
    }
    return total;
}

int main(void) {
    printf("%lld\n", sum_naive(1000000));
    return 0;
}
