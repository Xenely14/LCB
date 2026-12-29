#if defined(LIFECYCLE_LIBRARY) || defined(LIFECYCLE_EXECUTABLE)
#include <stdio.h>

static int state;
static int *closed;

__attribute__((constructor)) static void activate(void) {
    state = 43;
}

__attribute__((destructor)) static void deactivate(void) {
    if (closed) *closed = 97;
    else puts("closed");
}

#ifdef LIFECYCLE_EXECUTABLE
int main(void) {
    if (state != 43) return 1;
    puts("ready");
    return 0;
}
#else
int lifecycle_probe(int *result) {
    closed = result;
    return state;
}
#endif

#else
#include <dlfcn.h>

int main(int argc, char **argv) {
    int iteration;
    if (argc != 2) return 1;
    for (iteration = 0; iteration < 2; iteration++) {
        int closed = 0;
        void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        int (*probe)(int *);
        if (!library) return 2;
        probe = (int (*)(int *))dlsym(library, "lifecycle_probe");
        if (!probe || probe(&closed) != 43 || closed) return 3;
        if (dlclose(library) || closed != 97) return 4;
    }
    return 0;
}
#endif
