.text
.globl __C_specific_handler
__C_specific_handler:
    jmpq *__imp___C_specific_handler(%rip)
