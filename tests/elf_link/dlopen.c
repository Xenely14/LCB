#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

typedef int (*Probe)(int);

int library_bias = 17;

int library_hook(int value) {
    return value + 17;
}

static void *check_thread(void *argument) {
    Probe probe = *(Probe *)argument;
    static int failure;
    return probe(0) || probe(1) ? &failure : NULL;
}

int main(int argc, char **argv) {
    pthread_t thread;
    void *library, *symbol, *result;
    Probe probe;
    if (argc != 2) return 1;
    library = dlopen(argv[1], RTLD_LAZY);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    symbol = dlsym(library, "shared_probe");
    if (!symbol) {
        fprintf(stderr, "%s\n", dlerror());
        return 3;
    }
    memcpy(&probe, &symbol, sizeof probe);
    if (probe(0) || pthread_create(&thread, NULL, check_thread, &probe) ||
        pthread_join(thread, &result) || result || probe(1)) return 4;
    return dlclose(library) != 0;
}
