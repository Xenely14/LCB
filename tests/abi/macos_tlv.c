#include <pthread.h>
#include <stdint.h>

_Thread_local int host_tls = 71;
extern _Thread_local int ir_tls_initialized;

extern int *ir_tls_address(void);
extern int *host_tls_address(void);
extern int ir_tls_step(int increment, int mask);

static void *check_thread(void *argument) {
    int number = (int)(intptr_t)argument;
    int total = 43, external = 71;

    if (ir_tls_address() != &ir_tls_initialized || host_tls_address() != &host_tls ||
        (uintptr_t)ir_tls_address() % 16 || ir_tls_initialized != total || host_tls != external)
        return (void *)(intptr_t)1;

    for (int step = 1; step <= 256; step++) {
        int increment = (number + step) % 13 + 1;
        int mask = (step << 4) | number;
        total += increment;
        external ^= mask;
        if (ir_tls_step(increment, mask) != ((total + step) ^ external) ||
            ir_tls_initialized != total || host_tls != external)
            return (void *)(intptr_t)2;
    }
    return 0;
}

int main(void) {
    pthread_t threads[8];
    for (int index = 0; index < 8; index++)
        if (pthread_create(&threads[index], 0, check_thread, (void *)(intptr_t)index)) return 1;

    for (int index = 0; index < 8; index++) {
        void *result;
        if (pthread_join(threads[index], &result) || result) return 2;
    }
    return check_thread(0) != 0;
}
