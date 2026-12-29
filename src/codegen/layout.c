/* Sizes, alignments and field offsets, the same as C on the target platform. */
#include "codegen.h"

static TypeLayout int_layout(uint32_t bits) {
    TypeLayout layout = {0};
    uint64_t bytes = ((uint64_t)bits + 7) / 8;
    if (bytes <= 8) {
        layout.size = bytes <= 2 ? bytes : bytes <= 4 ? 4 : 8;
        layout.align = (uint32_t)layout.size;
    } else {
        layout.size = round_up(bytes, bytes <= 16 ? 16 : 8);
        layout.align = bytes <= 16 ? 16 : 8;
    }
    return layout;
}

uint64_t field_offset(const Compiler *compiler, IrType type, uint32_t field) {
    const uint64_t *offsets = compiler->field_offsets[type];
    return offsets ? offsets[field] : 0; /* Union members all start at zero. */
}

bool wide_integer_constant(const Compiler *compiler, IrOperand operand, Int128 *value) {
    const IrConstant *constant;
    if (!ir_is_constant(operand)) return false;
    constant = ir_constant(compiler->module, operand);
    value->high = 0;
    switch (constant->kind) {
    case IR_CONSTANT_INT:
    case IR_CONSTANT_BOOL: *value = constant->value; break;
    case IR_CONSTANT_NULL: value->low = 0; break;
    case IR_CONSTANT_SIZEOF: value->low = compiler->layouts[constant->type].size; break;
    case IR_CONSTANT_ALIGNOF: value->low = compiler->layouts[constant->type].align; break;
    case IR_CONSTANT_OFFSETOF:
        value->low = field_offset(compiler, constant->type, constant->index);
        break;
    default: return false;
    }
    return true;
}

bool integer_constant(const Compiler *compiler, IrOperand operand, uint64_t *value) {
    Int128 wide;
    if (!wide_integer_constant(compiler, operand, &wide)) return false;
    *value = wide.low;
    return true;
}

/* Zero denotes a runtime count. A fixed slot occupies at least one byte. */
bool stack_allocation_size(Compiler *compiler, const IrInstruction *instruction, uint64_t *bytes) {
    uint64_t element = compiler->layouts[instruction->type].size, count = 1;
    *bytes = 0;
    if (instruction->first && !integer_constant(compiler, instruction->first, &count)) return true;
    if (count > FRAME_LIMIT || (count && element > FRAME_LIMIT / count)) {
        compile_error(compiler, instruction->line, "alloca is too large for the stack");
        return false;
    }
    *bytes = element && count ? element * count : 1;
    return true;
}

static bool aggregate_layout(Compiler *compiler, IrType type, TypeLayout *layout) {
    const IrTypeInfo *type_info = &compiler->module->types.data[type];
    uint64_t *offsets = NULL;
    uint32_t index;
    uint64_t size;
    *layout = (TypeLayout){.align = 1, .over_aligned = type_info->align > 4};
    if (type_info->kind == IR_KIND_STRUCT && type_info->field_count) {
        offsets = arena_alloc(&compiler->arena, type_info->field_count * sizeof *offsets);
        compiler->field_offsets[type] = offsets;
    }
    for (index = 0; index < type_info->field_count; index++) {
        TypeLayout field_layout = compiler->layouts[type_info->fields[index]];
        if (!type_info->packed) {
            if (field_layout.align > layout->align) layout->align = field_layout.align;
            layout->over_aligned |= field_layout.over_aligned;
        }
        layout->irregular_size |= field_layout.irregular_size;
        if (offsets) {
            uint64_t offset = round_up(layout->size, type_info->packed ? 1 : field_layout.align);
            if (offset < layout->size || field_layout.size > UINT64_MAX - offset) return false;
            offsets[index] = offset;
            layout->size = offset + field_layout.size;
        } else if (field_layout.size > layout->size) {
            layout->size = field_layout.size;
        }
    }
    if (type_info->align > layout->align) layout->align = type_info->align;
    size = round_up(layout->size, layout->align);
    if (size < layout->size) return false;
    layout->size = size;
    if (type_info->field_count == 1) {
        const TypeLayout *field = &compiler->layouts[type_info->fields[0]];
        layout->single_float = field->single_float && field->size == size;
    }
    return true;
}

/* A type only refers to types with smaller indices, so one pass is enough. */
bool compute_layouts(Compiler *compiler) {
    IrModule *module = compiler->module;
    bool x86_32 = compiler->target == IR_TARGET_X86_32_LINUX;
    uint32_t pointer_size = ir_target_pointer_bits(compiler->target) / 8, index;
    uint64_t size_limit = pointer_size == 4 ? UINT32_MAX : UINT64_MAX;
    compiler->layouts =
        arena_alloc(&compiler->arena, (size_t)module->types.length * sizeof *compiler->layouts);
    compiler->field_offsets =
        arena_alloc(&compiler->arena, module->types.length * sizeof *compiler->field_offsets);
    for (index = 0; index < module->types.length; index++) {
        const IrTypeInfo *type_info = &module->types.data[index];
        TypeLayout layout = {.align = 1};
        switch (type_info->kind) {
        case IR_KIND_INT:
            layout = int_layout(type_info->bits);
            if (x86_32 && layout.size == 8) layout.align = 4;
            break;
        case IR_KIND_F32: layout.size = layout.align = 4; break;
        case IR_KIND_F64:
            layout.size = 8;
            layout.align = x86_32 ? 4 : 8;
            break;
        case IR_KIND_ISIZE:
        case IR_KIND_PTR:
            layout.size = layout.align = pointer_size;
            break;
        case IR_KIND_VALIST:
            /* i386, x86-64 Windows, Darwin ARM64 and RV64 store a single cursor. x86-64 SysV
             * ABI (Linux) uses a 4-field struct (gp_offset, fp_offset,
             * overflow_arg_area, reg_save_area: 4+4+8+8 = 24 bytes);
             * aarch64-linux's AAPCS64 uses a 5-field struct (stack, gr_top,
             * vr_top, gr_offs, vr_offs: 8+8+8+4+4 = 32 bytes, confirmed
             * against aarch64-gcc's own va_list layout). */
            layout.align = 8;
            switch (compiler->target) {
            case IR_TARGET_X86_32_LINUX:
            case IR_TARGET_X86_32_WINDOWS:
            case IR_TARGET_X86_32_WINDOWS_GNU: layout.size = layout.align = 4; break;
            case IR_TARGET_X86_64_WINDOWS:
            case IR_TARGET_AARCH64_WINDOWS:
            case IR_TARGET_AARCH64_MACOS:
            case IR_TARGET_RISCV64_LINUX: layout.size = 8; break;
            case IR_TARGET_AARCH64_LINUX: layout.size = 32; break;
            default: layout.size = 24; break;
            }
            break;
        case IR_KIND_ARRAY:
            layout = compiler->layouts[type_info->element];
            if (layout.size && type_info->count > size_limit / layout.size) goto too_large;
            layout.size *= type_info->count;
            layout.single_float &= type_info->count == 1;
            break;
        case IR_KIND_STRUCT:
        case IR_KIND_UNION:
            if (!aggregate_layout(compiler, index, &layout)) goto too_large;
            break;
        case IR_KIND_OPAQUE:
            layout.size = type_info->size;
            layout.align = type_info->align;
            layout.over_aligned = layout.align > 4;
            break;
        default: break;
        }
        if (layout.size > size_limit) goto too_large;
        layout.single_float |= ir_type_is_float(index);
        layout.irregular_size |= (layout.size & (layout.size - 1)) != 0;
        compiler->layouts[index] = layout;
    }
    return true;

too_large:
    compile_error(compiler, 0, "type layout exceeds the target address space");
    return false;
}
