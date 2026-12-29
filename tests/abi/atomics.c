#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE Thread;
#else
#include <pthread.h>
typedef pthread_t Thread;
#endif

extern uint32_t increment(_Atomic uint32_t *counter);
extern uint8_t compare_byte(_Atomic uint8_t *counter, uint8_t expected, uint8_t desired);
extern uint32_t compare_word(_Atomic uint32_t *counter, uint32_t expected, uint32_t desired);
extern uint64_t increment_wide(_Atomic uint64_t *counter);
extern uint64_t read_wide(_Atomic uint64_t *counter);

enum { WORKERS = 6, ITERATIONS = 12001 };

typedef struct {
    uint64_t sum;
    size_t lane;
} Worker;

static _Atomic uint32_t counter;
static _Atomic uint32_t word = UINT32_C(0x80000000);
static _Alignas(8) _Atomic uint64_t wide = UINT64_C(0xfffffffe);
static _Alignas(4) _Atomic uint8_t bytes[] = {17, 0, 0, 229};

static void run(Worker *worker) {
    _Atomic uint8_t *byte = &bytes[worker->lane];
    for (unsigned index = 0; index < ITERATIONS; index++) {
        uint8_t expected = atomic_load_explicit(byte, memory_order_relaxed), observed;
        uint32_t expected_word, observed_word;
        worker->sum += index % 2 ? increment(&counter)
                                 : atomic_fetch_add_explicit(&counter, 1, memory_order_relaxed);
        do {
            observed = compare_byte(byte, expected, (uint8_t)(expected + 1));
            if (observed == expected) break;
            expected = observed;
        } while (1);
        expected_word = atomic_load_explicit(&word, memory_order_relaxed);
        do {
            observed_word = compare_word(&word, expected_word, expected_word + 1);
            if (observed_word == expected_word) break;
            expected_word = observed_word;
        } while (1);
        increment_wide(&wide);
    }
}

#ifdef _WIN32
static DWORD WINAPI start(void *argument) { run(argument); return 0; }
#else
static void *start(void *argument) { run(argument); return NULL; }
#endif

int main(void) {
    Thread threads[WORKERS];
    Worker workers[WORKERS] = {0};
    uint64_t sum = 0, total = WORKERS * ITERATIONS;
    unsigned index;
    for (index = 0; index < WORKERS; index++) {
        workers[index].lane = 1 + index % 2;
#ifdef _WIN32
        threads[index] = CreateThread(NULL, 0, start, &workers[index], 0, NULL);
        if (!threads[index]) return 2;
#else
        if (pthread_create(&threads[index], NULL, start, &workers[index])) return 2;
#endif
    }
    for (index = 0; index < WORKERS; index++) {
#ifdef _WIN32
        if (WaitForSingleObject(threads[index], INFINITE) != WAIT_OBJECT_0) return 2;
        CloseHandle(threads[index]);
#else
        if (pthread_join(threads[index], NULL)) return 2;
#endif
        sum += workers[index].sum;
    }
    if (counter != total || sum != total * (total - 1) / 2 || word != UINT32_C(0x80000000) + total ||
        read_wide(&wide) != UINT64_C(0xfffffffe) + total || bytes[0] != 17 || bytes[3] != 229 ||
        bytes[1] != (uint8_t)(total / 2) || bytes[2] != (uint8_t)(total / 2))
        return 1;
    puts("C and IR atomics passed under contention");
    return 0;
}
