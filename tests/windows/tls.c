#include <stdint.h>
#include <windows.h>
#ifdef TEST_CRT
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#endif

__declspec(align(64)) __declspec(thread) int host_tls = 71;
int *tls_address(void);
int tls_step(int increment);

static DWORD WINAPI check_thread(void *argument) {
    int step, increment = (int)(uintptr_t)argument;
    int *address = tls_address();
    if ((uintptr_t)address % 16 || (uintptr_t)&host_tls % 64 || *address != 43 || host_tls != 71) return 1;
    for (step = 1; step <= 20; step++) {
        int value = 43 + step * increment;
        if (tls_step(increment) != value + step || *address != value || host_tls != 71 + step) return 2;
    }
    return 0;
}

#ifndef TEST_CRT_DLL
static int check_tls(void) {
    enum { THREAD_COUNT = 8 };
    HANDLE threads[THREAD_COUNT];
    uintptr_t index;
    for (index = 0; index < THREAD_COUNT; index++) {
        threads[index] = CreateThread(NULL, 0, check_thread, (void *)(index + 1), 0, NULL);
        if (!threads[index]) return 3;
    }
    if (check_thread((void *)(uintptr_t)(THREAD_COUNT + 1))) return 4;
    for (index = 0; index < THREAD_COUNT; index++) {
        DWORD status;
        if (WaitForSingleObject(threads[index], 5000) != WAIT_OBJECT_0 ||
            !GetExitCodeThread(threads[index], &status) || status) return 5;
        CloseHandle(threads[index]);
    }
    return 0;
}
#endif

#ifdef TEST_CRT
static int initialized;

static int finish_initialization(void) {
    if (initialized != 1) return 7;
    initialized = 2;
    return 0;
}

static int begin_initialization(void) {
    initialized = 1;
    return 0;
}

#if defined(_M_IX86) && defined(_MSC_VER)
static int check_safe_seh(HMODULE image) {
    const uint8_t *base = (const uint8_t *)image;
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS32 *nt = (const IMAGE_NT_HEADERS32 *)(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY *directory = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_LOAD_CONFIG];
    const IMAGE_LOAD_CONFIG_DIRECTORY32 *config =
        (const IMAGE_LOAD_CONFIG_DIRECTORY32 *)(base + directory->VirtualAddress);
    if (!directory->VirtualAddress ||
        directory->Size < offsetof(IMAGE_LOAD_CONFIG_DIRECTORY32, SEHandlerCount) + sizeof config->SEHandlerCount ||
        !config->SEHandlerCount || !config->SecurityCookie ||
        config->SEHandlerTable < (uintptr_t)base ||
        config->SEHandlerTable - (uintptr_t)base >= nt->OptionalHeader.SizeOfImage) return 9;
    __try {
        RaiseException(0xE0000001u, 0, 0, NULL);
    } __except (GetExceptionCode() == 0xE0000001u ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return 0;
    }
    return 10;
}
#endif

#pragma section(".CRT$XIC", read)
#pragma section(".CRT$XIB", read)
__declspec(allocate(".CRT$XIC")) int (*const crt_last)(void) = finish_initialization;
__declspec(allocate(".CRT$XIB")) int (*const crt_first)(void) = begin_initialization;

#ifdef TEST_CRT_DLL
static HMODULE instance;
static int *detach_flags;

BOOL WINAPI DllMain(HINSTANCE image, DWORD reason, void *reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) instance = image;
    if (reason == DLL_PROCESS_DETACH && detach_flags) *detach_flags = 7;
    return TRUE;
}

__declspec(dllexport) void dll_watch_detach(int *flags) { detach_flags = flags; }

__declspec(dllexport) int dll_state(void) {
    int *status, result;
    if (!instance || initialized != 2) return 0;
    status = malloc(sizeof *status);
    if (!status) return 0;
    *(volatile int *)status = (int)check_thread((void *)(uintptr_t)3);
    result = *status;
    free(status);
#if defined(_M_IX86) && defined(_MSC_VER)
    if (!result) result = check_safe_seh(instance);
#endif
    return result ? 0 : 123;
}
#else
int main(int argc, char **argv) {
    int *value = malloc(sizeof *value);
    if (!value || argc != 2 || argv[1][0] != 'v' || initialized != 2) return 6;
    *value = check_tls();
    int status = *value;
    free(value);
#if defined(_M_IX86) && defined(_MSC_VER)
    if (!status) status = check_safe_seh(GetModuleHandleW(NULL));
#endif
    if (printf("CRT and TLS status %d\n", status) < 0) return 8;
    return status;
}
#endif
#else
void start(void) { ExitProcess((UINT)check_tls()); }
#endif
