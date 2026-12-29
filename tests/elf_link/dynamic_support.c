int library_counter = 13;
extern int library_alias __attribute__((alias("library_counter")));
int library_word = 19;
_Thread_local _Alignas(64) int library_tls = 23;
_Thread_local _Alignas(64) int library_zero;

__attribute__((constructor)) static void start_library(void) {
    library_alias++;
}

int step_library(void) {
    return library_counter + ++library_tls;
}

static _Thread_local volatile unsigned char private_tls[32768];
static int hidden_value = 7;
static int *volatile hidden_pointer = &hidden_value;

int library_hook(int value) {
    return value + 1;
}

static int (*volatile hook_pointer)(int) = library_hook;

int shared_probe(int expected) {
    if (private_tls[32767] != expected || library_tls != 23 + expected) return 1;
    if (library_hook(expected) != 17 + expected || hook_pointer(expected) != 17 + expected) return 2;
    if (*hidden_pointer != 7) return 3;
    private_tls[32767]++;
    library_tls++;
    return 0;
}
