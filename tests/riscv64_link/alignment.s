.text
.option rvc
.globl _start
.type _start, @function
_start:
    c.nop
    .p2align 3
.Laddress:
    auipc a1, %pcrel_hi(aligned_code)
    .p2align 4
    addi a1, a1, %pcrel_lo(.Laddress)
    andi a2, a1, 31
    bnez a2, .Lfail
    lla a2, saved_address
    ld a2, 0(a2)
    bne a1, a2, .Lfail
    call aligned_code
    li a1, 21
    bne a0, a1, .Lfail
    li a0, 0
    j .Lexit
.Lfail:
    li a0, 1
.Lexit:
    li a7, 93
    ecall
.size _start, .-_start

.p2align 5
.type aligned_code, @function
aligned_code:
    li a0, 21
    ret
.size aligned_code, .-aligned_code

.section .rodata
.p2align 3
saved_address:
    .dword aligned_code
.section .note.GNU-stack,"",@progbits
