#include <stdarg.h>
#include <stdint.h>
#include <windows.h>

typedef struct { uint8_t value; } Byte;
typedef struct { double value; } Double;
typedef struct { int32_t first, middle, last; } Triple;
typedef __declspec(align(16)) struct { int32_t value; } Aligned;
#pragma pack(push, 1)
typedef struct { uint8_t tag; uint16_t value; } Packed;
#pragma pack(pop)

Byte ir_byte(Byte value);
Double ir_double(Double value);
Packed __fastcall ir_packed(int32_t first, Packed value, int32_t last);
Triple __stdcall ir_triple(int32_t first, Triple value, int32_t last);
Aligned __fastcall ir_aligned(int32_t first, Aligned value, int32_t last);
Packed ir_variadic(int32_t first, ...);

#ifdef __clang__
typedef Packed (__attribute__((thiscall)) *Method)(const uint8_t *, Packed, int32_t);
Packed __attribute__((thiscall)) ir_method(const uint8_t *context, Packed value, int32_t last, Method callback);

static Packed __attribute__((thiscall)) host_method(const uint8_t *context, Packed value, int32_t last) {
    value.tag += *context;
    value.value += (uint16_t)last;
    return value;
}
#endif

int _fltused = 0x9875;

Byte host_byte(Byte value) {
    value.value ^= 0x5a;
    return value;
}

Double host_double(Double value) {
    value.value += 5.25;
    return value;
}

Packed __fastcall host_packed(int32_t first, Packed value, int32_t last) {
    value.tag += (uint8_t)first;
    value.value += (uint16_t)last;
    return value;
}

Triple __stdcall host_triple(int32_t first, Triple value, int32_t last) {
    value.first += first;
    value.last += last;
    return value;
}

Aligned __fastcall host_aligned(int32_t first, Aligned value, int32_t last) {
    volatile uintptr_t address = (uintptr_t)&value;
    value.value = address % 16 ? -1 : value.value + 3 * first + last;
    return value;
}

Packed host_variadic(int32_t first, ...) {
    va_list list;
    va_start(list, first);
    Packed value = va_arg(list, Packed);
    int32_t last = va_arg(list, int32_t);
    va_end(list);
    value.tag += (uint8_t)first;
    value.value += (uint16_t)last;
    return value;
}

static int check_aggregates(void) {
    unsigned round;
    for (round = 0; round < 64; round++) {
        Byte byte = {(uint8_t)round};
        Double real = {(double)round};
        Packed packed = {17, 1000};
        Triple triple = {101, 200, 307};
        Aligned aligned = {83};
        if (ir_byte(byte).value != (round ^ 0x5a)) return 1;
        if (ir_double(real).value != real.value + 5.25) return 2;
        Packed changed = ir_packed(23, packed, 43);
        if (changed.tag != 60 || changed.value != 1023) return 3;
        Triple returned = ir_triple(17, triple, 31);
        if (returned.first != 132 || returned.middle != 200 || returned.last != 324) return 4;
        if (ir_aligned(13, aligned, 37).value != 207 || aligned.value != 83) return 5;
        changed = ir_variadic(11, packed, 29);
        if (changed.tag != 46 || changed.value != 1011) return 6;
#ifdef __clang__
        uint8_t context = (uint8_t)round;
        changed = ir_method(&context, packed, 45, host_method);
        if (changed.tag != 17 + context || changed.value != 1045) return 7;
#endif
    }
    return 0;
}

void start(void) { ExitProcess((unsigned)check_aggregates()); }
