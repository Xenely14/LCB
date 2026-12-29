.text
.globl read_copy
.type read_copy, @function
read_copy:
    lla a0, library_counter
    lw a0, 0(a0)
    ret
.size read_copy, .-read_copy
.section .note.GNU-stack,"",@progbits
