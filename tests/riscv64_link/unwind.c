#include <unwind.h>

static _Unwind_Reason_Code count_frame(struct _Unwind_Context *context, void *argument) {
    unsigned *count = argument;
    if (_Unwind_GetIP(context)) (*count)++;
    return _URC_NO_REASON;
}

static __attribute__((noinline)) unsigned unwind_here(void) {
    unsigned count = 0;
    _Unwind_Backtrace(count_frame, &count);
    return count;
}

static __attribute__((noinline)) unsigned unwind_parent(void) {
    return unwind_here();
}

int main(void) {
    /* Walk from the fixture into the glibc archive's startup frames. */
    return unwind_parent() < 4;
}
