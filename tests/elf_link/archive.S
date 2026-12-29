/* The first object owns the group. Pulling either discarded definition
 * of main would also pull a second strong definition of marker. */

/* Matching names must not overlay initialized bytes with zero-filled data. */
#ifdef REAL
    .section .store,"aw",@nobits
scratch:
    .zero 4
#else
    .section .store,"aw",@progbits
    .globl marker
marker:
    .long 42
#endif

#if defined(FIRST) || defined(GROUP)
    .section .text.chosen,"axG",@progbits,chosen,comdat
    .byte 0
#elif defined(DEBUG_ONLY)
    .section .debug_info,"",@progbits
#else
    .text
#endif

#ifndef FIRST
    .globl main
main:
#ifdef REAL
    movl $1, scratch(%rip)
#endif
    mov marker(%rip), %eax
    ret
#endif
