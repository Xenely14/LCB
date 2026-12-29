#ifndef CODEGEN_DATA_H
#define CODEGEN_DATA_H

#include "codegen.h"
#include "object/object.h"

/* A null object selects assembly output. */
void emit_data(Compiler *compiler, Object *object, const IrSymbol *symbol);
void emit_pool(Compiler *compiler, Object *object);
void emit_exports(Compiler *compiler, Object *object);
ObjSection *function_section(Compiler *compiler, Object *object, const IrSymbol *symbol);

#endif
