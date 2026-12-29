.data
.p2align 3
.globl lib_fini_observer
lib_fini_observer:
    .quad 0
.globl lib_startup_state
lib_startup_state:
    .long 0

.text
.hidden lib_initial
first:
    movl lib_initial(%rip), %eax
    movl %eax, lib_startup_state(%rip)
    ret
second:
    addl $20, lib_startup_state(%rip)
    ret
cleanup:
    mov lib_fini_observer(%rip), %rax
    test %rax, %rax
    jz 1f
    movl $3, (%rax)
1:
    ret

.section .init_array.220,"aw",@init_array
.p2align 3
    .quad second
.section .init_array.101,"aw",@init_array
.p2align 3
    .quad first
.section .fini_array.220,"aw",@fini_array
.p2align 3
    .quad cleanup
.section .note.GNU-stack,"",@progbits
