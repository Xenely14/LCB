.text
resolve:
    mov lib_counter@GOTPCREL(%rip), %rdx
    cmpl $42, (%rdx)
    jne fallback_address
    mov lib_square@GOTPCREL(%rip), %rax
    ret
fallback_address:
    lea fallback(%rip), %rax
    ret
fallback:
    mov $-1, %eax
    ret

.globl lib_ifunc, lib_protected_ifunc
.protected lib_protected_ifunc
.type lib_ifunc, @gnu_indirect_function
.type lib_protected_ifunc, @gnu_indirect_function
.set lib_ifunc, resolve
.set lib_protected_ifunc, resolve

.section .data.rel.ro,"aw",@progbits
.p2align 3
.globl lib_ifunc_table
.type lib_ifunc_table, @object
lib_ifunc_table:
    .quad lib_ifunc, lib_protected_ifunc
.size lib_ifunc_table, .-lib_ifunc_table

.section .note.GNU-stack,"",@progbits
