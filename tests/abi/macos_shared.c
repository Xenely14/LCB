#include <stdint.h>

/* The dylib's dependency adds 11 to its argument. */
extern int library_value;
extern int *library_pointer;
extern int (*library_function)(int);
extern int (*dependency_pointer)(int);
int library_result(int value);
int *library_tls_address(void);

int main(void) {
    int *tls = library_tls_address();
    if (!tls || (uintptr_t)tls % 16 || *tls != 43) return 1;
    if (library_pointer != &library_value || *library_pointer != 7) return 2;
    if (library_function != library_result || library_function(3) != 40) return 3;
    if (dependency_pointer(3) != 14) return 4;
    library_value = 9;
    *tls = 51;
    if (library_result(3) != 42 || library_tls_address() != tls || *tls != 51) return 5;
    return 0;
}
