/* libFuzzer target: make fuzz (needs clang). */
#include <stdint.h>

#include "roundtrip.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    IrError error;
    roundtrip((const char *)data, size, &error);
    return 0;
}
