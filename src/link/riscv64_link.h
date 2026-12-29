#ifndef RISCV64_LINK_H
#define RISCV64_LINK_H

#include "object/object.h"

/* Consume R_RISCV_ALIGN and update positions in the input sections. */
const char *riscv64_resolve_alignment(Object *object);

/* Insert the resolved absolute value or displacement at the relocation site. */
const char *riscv64_apply_relocation(char *field, uint8_t kind, uint64_t value);
const char *riscv64_apply_uleb128(char *field, size_t available, uint64_t value);

#endif
