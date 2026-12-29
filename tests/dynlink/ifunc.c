/* Build twice, with and without IFUNC_PROVIDER, to preserve the call, GOT
 * and absolute pointer relocations between the two translation units. */
#ifdef IFUNC_PROVIDER
static int selected(int value) { return value * 7 + 3; }
static int (*resolve_selected(void))(int) { return selected; }
int dispatched(int value) __attribute__((ifunc("resolve_selected")));
#else
#include <stdio.h>
#include <string.h>

int dispatched(int value);
static int (*volatile initialized)(int) = dispatched;
static void *(*volatile copy_bytes)(void *, const void *, size_t) = memcpy;

int main(void) {
    const char expected[] = "IFUNC";
    char copy[sizeof expected];
    int (*volatile indirect)(int) = dispatched;
    if (dispatched(4) != 31 || initialized(5) != 38 || indirect(6) != 45) return 1;
    if (copy_bytes(copy, expected, sizeof expected) != copy || strcmp(copy, expected)) return 2;
    puts("static IFUNC passed");
    return 0;
}
#endif
