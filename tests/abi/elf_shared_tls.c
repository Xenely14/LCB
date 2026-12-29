#include <pthread.h>
#include <stdint.h>

/* The dependency exports foreign_tls initialized to 71 and foreign_value initialized to 23. */
#ifdef LOAD_TLS_LIBRARY
#include <dlfcn.h>

static void *library;
static int *(*initialized_address)(void);
static int *(*zero_address)(void);
static int *(*foreign_address)(void);
static int **(*local_pointer_address)(void);
static int **(*foreign_pointer_address)(void);
#else
extern _Thread_local int tls_initialized, foreign_tls;
int *initialized_address(void);
int *zero_address(void);
int *foreign_address(void);
int **local_pointer_address(void);
int **foreign_pointer_address(void);
#endif

static void *check_thread(void *argument) {
    int step, increment = (int)(uintptr_t)argument;
    int *initialized = initialized_address();
    int *zeroed = zero_address();
    int *foreign = foreign_address();
    int **local_pointer = local_pointer_address();
    int **foreign_pointer = foreign_pointer_address();
    if (!initialized || !zeroed || !foreign) return (void *)(uintptr_t)1;
    if (*initialized != 43 || *zeroed != 0 || *foreign != 71 || (uintptr_t)zeroed % 16)
        return (void *)(uintptr_t)2;
#ifdef LOAD_TLS_LIBRARY
    if (initialized != dlsym(library, "tls_initialized") || foreign != dlsym(library, "foreign_tls"))
#else
    if (initialized != &tls_initialized || foreign != &foreign_tls)
#endif
        return (void *)(uintptr_t)3;
    if (!local_pointer || !*local_pointer || **local_pointer != 19 ||
        !foreign_pointer || !*foreign_pointer || **foreign_pointer != 23) return (void *)(uintptr_t)4;
    *local_pointer = initialized;
    *foreign_pointer = foreign;
    for (step = 1; step <= 20; step++) {
        *initialized += increment;
        *zeroed += 1;
        *foreign += increment + 1;
        if (**local_pointer != 43 + step * increment || *zeroed != step ||
            **foreign_pointer != 71 + step * (increment + 1)) return (void *)(uintptr_t)5;
    }
    return NULL;
}

int main(int argc, char **argv) {
    enum { THREAD_COUNT = 8 };
    pthread_t workers[THREAD_COUNT];
    uintptr_t index;
#ifdef LOAD_TLS_LIBRARY
    if (argc != 2 || !(library = dlopen(argv[1], RTLD_NOW))) return 5;
    initialized_address = (int *(*)(void))dlsym(library, "initialized_address");
    zero_address = (int *(*)(void))dlsym(library, "zero_address");
    foreign_address = (int *(*)(void))dlsym(library, "foreign_address");
    local_pointer_address = (int **(*)(void))dlsym(library, "local_pointer_address");
    foreign_pointer_address = (int **(*)(void))dlsym(library, "foreign_pointer_address");
    if (!initialized_address || !zero_address || !foreign_address ||
        !local_pointer_address || !foreign_pointer_address) return 6;
#else
    (void)argc;
    (void)argv;
#endif
    for (index = 0; index < THREAD_COUNT; index++) {
        if (pthread_create(&workers[index], NULL, check_thread, (void *)(index + 1))) return 7;
    }
    if (check_thread((void *)(uintptr_t)(THREAD_COUNT + 1))) return 8;
    for (index = 0; index < THREAD_COUNT; index++) {
        void *status;
        if (pthread_join(workers[index], &status) || status) return 9;
    }
#ifdef LOAD_TLS_LIBRARY
    if (dlclose(library)) return 10;
#endif
    return 0;
}
