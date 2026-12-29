.text
.global _start
.type _start, @function
.weak optional_hook
_start:
    .option push
    .option pic
    la t0, optional_hook
    .option pop
    beqz t0, 1f
    jalr t0
1:
    call check_elf
    li a7, 93
    ecall
.size _start, .-_start

.global set_test_tp
.type set_test_tp, @function
set_test_tp:
    mv tp, a0
    ret
.size set_test_tp, .-set_test_tp
.section .note.GNU-stack,"",@progbits
