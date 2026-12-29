#include <windows.h>
#include <stdarg.h>
#include <string.h>

typedef int (*Answer)(void);
typedef void (*Raise)(const DWORD *);
typedef int (*ReadArguments)(int, double, ...);
typedef int (*PassArguments)(ReadArguments);
typedef int (*StackProbe)(SIZE_T, const DWORD *);
struct Hfa { double a, b, c; };

static int check_arguments(int marker, double named, ...) {
    va_list list;
    int total, index;
    struct Hfa aggregate;
    va_start(list, named);
    total = marker + (int)named;
    total += va_arg(list, int);
    total += (int)va_arg(list, double);
    aggregate = va_arg(list, struct Hfa);
    total += (int)(aggregate.a + aggregate.b + aggregate.c);
    for (index = 0; index < 5; index++) total += va_arg(list, int);
    va_end(list);
    return total;
}

static DWORD WINAPI thread_count(void *context) {
    Answer *next_count = context;
    return (*next_count)() == 42 && (*next_count)() == 43 ? 0 : 1;
}

int main(int argc, char **argv) {
    HMODULE library;
    HANDLE thread;
    FARPROC symbol;
    Answer answer, next_count;
    Raise raise_from_ir;
    ReadArguments read_arguments;
    PassArguments pass_arguments;
    StackProbe stack_probe;
    DWORD code = 0xe0000043u, status;
    int handled = 0;
    if (argc != 2 || !(library = LoadLibraryA(argv[1]))) return 1;
    symbol = GetProcAddress(library, "answer");
    if (!symbol) return 2;
    memcpy(&answer, &symbol, sizeof answer);
    symbol = GetProcAddress(library, "raise_from_ir");
    if (!symbol) return 3;
    memcpy(&raise_from_ir, &symbol, sizeof raise_from_ir);
    if (answer() != 43) return 4;
    __try {
        raise_from_ir(&code);
    } __except (GetExceptionCode() == code ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        handled = 1;
    }
    if (!handled) return 5;
    symbol = GetProcAddress(library, "next_count");
    if (!symbol) return 6;
    memcpy(&next_count, &symbol, sizeof next_count);
    if (next_count() != 42) return 7;
    thread = CreateThread(NULL, 0, thread_count, &next_count, 0, NULL);
    if (!thread) return 8;
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeThread(thread, &status)) return 9;
    if (!CloseHandle(thread) || status || next_count() != 43) return 10;
    symbol = GetProcAddress(library, "read_arguments");
    if (!symbol) return 11;
    memcpy(&read_arguments, &symbol, sizeof read_arguments);
    symbol = GetProcAddress(library, "pass_arguments");
    if (!symbol) return 12;
    memcpy(&pass_arguments, &symbol, sizeof pass_arguments);
    if (read_arguments(3, 4.5, 7, 6.5, (struct Hfa){1.0, 2.0, 3.0}, 10, 11, 12, 13, 14) != 37) return 13;
    if (pass_arguments(check_arguments) != 86) return 14;
    symbol = GetProcAddress(library, "stack_probe");
    if (!symbol) return 15;
    memcpy(&stack_probe, &symbol, sizeof stack_probe);
    if (stack_probe(9472, NULL) != 88) return 16;
    handled = 0;
    __try {
        stack_probe(12160, &code);
    } __except (GetExceptionCode() == code ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        handled = 1;
    }
    return handled && FreeLibrary(library) ? 0 : 17;
}
