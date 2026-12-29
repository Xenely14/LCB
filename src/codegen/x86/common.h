/* Hardware conventions shared by both x86 modes. */
#ifndef X86_COMMON_H
#define X86_COMMON_H

#include "codegen/codegen.h"

#define BIT(reg) (1u << (reg)) /* register mask within one class */
#define X86_STACK_PAGE 4096 /* Windows commits one stack page at a time. */

/* Conditions follow the hardware encoding. Toggle bit zero to invert. */
enum {
    COND_O, COND_NO, COND_B, COND_AE, COND_E, COND_NE, COND_BE, COND_A,
    COND_S, COND_NS, COND_P, COND_NP, COND_L, COND_GE, COND_LE, COND_G
};

/* x87 and SSE set the same flags for unordered operands. Compare < and
 * <= in reverse so unordered is false. Equality also needs the parity flag. */
static inline int x86_condition(int opcode) {
    static const uint8_t conditions[] = {
        COND_E, COND_NE, COND_L, COND_LE, COND_G, COND_GE, COND_B, COND_BE, COND_A, COND_AE,
        COND_E, COND_NE, COND_A, COND_AE, COND_A, COND_AE, COND_NP, COND_P
    };
    return conditions[opcode - IR_OP_EQ];
}

static inline bool x86_single_condition(int opcode) {
    return opcode != IR_OP_FEQ && opcode != IR_OP_FNE;
}

#endif
