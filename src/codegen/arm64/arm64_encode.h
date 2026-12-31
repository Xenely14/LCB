#ifndef ARM64_ENCODE_H
#define ARM64_ENCODE_H

#include "arm64.h"
#include "object/object.h"

bool arm64_function_object(Compiler *compiler, Object *object, const IrSymbol *symbol);
bool arm64_naked(ObjSection *section, const char *text);

#endif
