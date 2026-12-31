#ifndef RISCV64_ENCODE_H
#define RISCV64_ENCODE_H

#include "codegen/codegen.h"
#include "object/object.h"

bool riscv64_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol);
bool riscv64_naked(ObjSection *section, const char *text);

#endif
