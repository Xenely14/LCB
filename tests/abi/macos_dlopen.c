#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int *(*TlsAddress)(void);
typedef int (*LibraryResult)(int);

static void *check_thread(void *argument) {
    TlsAddress address = *(TlsAddress *)argument;
    int *cell = address();
    static int failure;
    if (!cell || (uintptr_t)cell % 16 || *cell != 43) return &failure;
    *cell = 97;
    return address() == cell && *cell == 97 ? NULL : &failure;
}

int main(int argc, char **argv) {
    void *library, *result, *address_symbol, *result_symbol;
    TlsAddress address;
    LibraryResult library_result;
    pthread_t thread;
    int *cell;

    if (argc != 2) return 1;
    library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }
    address_symbol = dlsym(library, "library_tls_address");
    result_symbol = dlsym(library, "library_result");
    if (!address_symbol || !result_symbol) return 3;
    memcpy(&address, &address_symbol, sizeof address);
    memcpy(&library_result, &result_symbol, sizeof library_result);
    cell = address();
    if (!cell || (uintptr_t)cell % 16 || *cell != 43 || library_result(3) != 40) return 4;
    *cell = 59;
    if (pthread_create(&thread, NULL, check_thread, &address) ||
        pthread_join(thread, &result) || result || address() != cell || *cell != 59) return 5;
    return dlclose(library) != 0;
}
