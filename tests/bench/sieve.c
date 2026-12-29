/* The same algorithm in C, for comparison with sieve.ir. */
#include <stdio.h>
#include <string.h>
#include <time.h>

#define N 2000000
#define REPEATS 50

static unsigned char sieve[N];

static long long run_sieve(void) {
    long long count = 0;
    long long i, j, k;
    memset(sieve, 0, N);
    for (i = 2; i * i < N; i++)
        if (!sieve[i])
            for (j = i * i; j < N; j += i) sieve[j] = 1;
    for (k = 2; k < N; k++)
        if (!sieve[k]) count++;
    return count;
}

int main(void) {
    clock_t start = clock();
    long long last_count = 0;
    int iteration;
    for (iteration = 0; iteration < REPEATS; iteration++) last_count = run_sieve();
    clock_t end = clock();
    printf("primes %lld clocks %lld\n", last_count, (long long)(end - start));
    return 0;
}
