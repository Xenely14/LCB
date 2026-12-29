#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <pthread.h>
#include <stdint.h>

extern int named_entry(void);
extern int advance_named_tls(void);
extern int named_word;
extern int *const named_pointer;
extern const int named_constant;

static int contains(const struct mach_header_64 *header, const char *segment,
                    const char *section, uintptr_t address) {
    unsigned long size = 0;
    uintptr_t begin = (uintptr_t)getsectiondata(header, segment, section, &size);
    return begin && address >= begin && address - begin < size;
}

static void *check_thread(void *argument) {
    int *valid = argument;
    *valid = advance_named_tls() == 44 && advance_named_tls() == 45;
    return NULL;
}

int main(void) {
    Dl_info image;
    pthread_t thread;
    int valid = 0;
    uintptr_t entry = (uintptr_t)named_entry;
    if (named_entry() != 43 || entry % 64 || !dladdr((const void *)entry, &image)) return 1;
    if (named_pointer != &named_word || named_word != 42 || named_constant != 1) return 2;
    if (!contains(image.dli_fbase, "__TEXT", ".hot", entry) ||
        !contains(image.dli_fbase, "__TEXT", ".values", (uintptr_t)&named_constant) ||
        !contains(image.dli_fbase, "__DATA", ".words extra", (uintptr_t)&named_word) ||
        !contains(image.dli_fbase, "__DATA", ".pointers", (uintptr_t)&named_pointer)) return 3;
    if (advance_named_tls() != 44 || pthread_create(&thread, NULL, check_thread, &valid)) return 4;
    if (pthread_join(thread, NULL) || !valid || advance_named_tls() != 45) return 5;
    return 0;
}
