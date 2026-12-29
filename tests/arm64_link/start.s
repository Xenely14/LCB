    .text
    .global _start
    .type _start, %function
    .weak optional_hook
_start:
    bl optional_hook
    bl check_elf
    mov x8, #93
    svc #0
    .global set_test_tp
    .type set_test_tp, %function
set_test_tp:
    msr tpidr_el0, x0
    ret
    .section .note.GNU-stack,"",%progbits
