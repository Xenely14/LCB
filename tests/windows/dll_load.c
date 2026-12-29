#include <stdint.h>
#include <windows.h>

typedef int (*ReadState)(void);
typedef void (*WatchDetach)(int *);

static ReadState read_state;

static DWORD WINAPI check_thread(void *argument) {
    (void)argument;
    return read_state() == 123 ? 0 : 1;
}

int wmain(int argc, wchar_t **argv) {
    const uintptr_t preferred = (uintptr_t)(sizeof(uintptr_t) == 8 ? UINT64_C(0x180000000) : UINT32_C(0x10000000));
    int detach_flags = 0;
    void *reservation;
    HMODULE library;
    WatchDetach watch_detach;
    HANDLE worker;
    DWORD status;
    if (argc != 2) return 1;
    reservation = VirtualAlloc((void *)preferred, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
    library = LoadLibraryW(argv[1]);
    if (!library || (uintptr_t)library == preferred) return 2;
    read_state = (ReadState)GetProcAddress(library, "dll_state");
    watch_detach = (WatchDetach)GetProcAddress(library, "dll_watch_detach");
    if (!read_state || !watch_detach || read_state() != 123) return 3;
    worker = CreateThread(NULL, 0, check_thread, NULL, 0, NULL);
    if (!worker || WaitForSingleObject(worker, 5000) != WAIT_OBJECT_0 ||
        !GetExitCodeThread(worker, &status) || status) return 4;
    CloseHandle(worker);
    watch_detach(&detach_flags);
    if (!FreeLibrary(library) || detach_flags != 7) return 5;
    if (reservation) VirtualFree(reservation, 0, MEM_RELEASE);
    return 0;
}
