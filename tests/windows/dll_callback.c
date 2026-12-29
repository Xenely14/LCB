#include <windows.h>

void record_notification(int digit, int flag, int reason);

#ifdef EARLY_CALLBACK
#define CALLBACK_SECTION ".CRT$XLB"
#define CALLBACK_NAME early_callback
#define CALLBACK_DIGIT 1
#define CALLBACK_FLAG 1
#else
#define CALLBACK_SECTION ".CRT$XLC"
#define CALLBACK_NAME late_callback
#define CALLBACK_DIGIT 2
#define CALLBACK_FLAG 2
#endif

#pragma section(".CRT$XLB", read)
#pragma section(".CRT$XLC", read)

static void NTAPI notify(void *module, DWORD reason, void *reserved) {
    (void)module;
    (void)reserved;
    if (GetCurrentThreadId()) record_notification(CALLBACK_DIGIT, CALLBACK_FLAG, (int)reason);
}

__declspec(allocate(CALLBACK_SECTION)) PIMAGE_TLS_CALLBACK const CALLBACK_NAME = notify;
