    .text
    .globl _start
_start:
    leaq far_value(%rip), %rax
    ret

    .bss
    .space 0x80000000
far_value:
    .zero 8

    .section .note.GNU-stack,"",@progbits
