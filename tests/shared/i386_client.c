#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int host_value = 37;
int plugin_interposed = 61;
_Thread_local int host_tls = 71;

int host_scale(int input) {
    return 3 * input - 7;
}

static int *(*plugin_address)(void);
static int *(*host_address)(void);
static int (*add_local)(int, int, int, int);

static void *check_thread(void *argument) {
    int number = (int)(intptr_t)argument;
    int *plugin = plugin_address();
    int *host = host_address();
    if (plugin == host || host != &host_tls || *plugin != 43 || *host != 71)
        return (void *)(intptr_t)1;

    *plugin = 105 + number;
    host_tls = 230 + number;
    if (plugin != plugin_address() || *plugin_address() != 105 + number || *host_address() != 230 + number)
        return (void *)(intptr_t)2;

    for (int iteration = 0; iteration < 512; iteration++) {
        int expected = 29 + iteration * (number + 21);
        if (add_local(number, 5, 7, 9) != expected) return (void *)(intptr_t)3;
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "%s\n", dlerror());
        return 2;
    }

    int (*score)(int) = (int (*)(int))dlsym(library, "plugin_score");
    const char *(*message)(void) = (const char *(*)(void))dlsym(library, "plugin_text");
    double (*add_float)(double) = (double (*)(double))dlsym(library, "plugin_float");
    int *value = dlsym(library, "plugin_value");
    plugin_address = (int *(*)(void))dlsym(library, "plugin_tls_address");
    host_address = (int *(*)(void))dlsym(library, "host_tls_address");
    add_local = (int (*)(int, int, int, int))dlsym(library, "add_local_tls");
    if (!score || !message || !add_float || !value || !plugin_address || !host_address || !add_local)
        return 3;
    if (*value != 23 || strcmp(message(), "private data") != 0 || add_float(0.75) != 3.0)
        return 4;
    for (int input = -100; input < 100; input++) {
        *value = input % 17;
        host_value = input % 13;
        plugin_interposed = input % 11;
        int expected = host_scale(input + 19 + host_value + *value + plugin_interposed);
        if (score(input) != expected) return 5;
    }

    enum { thread_count = 8 };
    pthread_t threads[thread_count];
    for (int number = 0; number < thread_count; number++) {
        if (pthread_create(&threads[number], NULL, check_thread, (void *)(intptr_t)number)) return 6;
    }
    for (int number = 0; number < thread_count; number++) {
        void *result = NULL;
        if (pthread_join(threads[number], &result) || result) {
            fprintf(stderr, "Thread %d failed with result %ld\n", number, (long)(intptr_t)result);
            return 7;
        }
    }
    if (plugin_address() != dlsym(library, "plugin_tls") || *plugin_address() != 43 ||
        host_address() != &host_tls || host_tls != 71 || add_local(0, 0, 0, 0) != 29)
        return 8;
    if (dlclose(library)) return 9;
    puts("i386 shared symbols, interposition and TLS passed");
    return 0;
}
