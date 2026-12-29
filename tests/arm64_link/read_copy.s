.text
.global read_copy
.type read_copy, %function
read_copy:
    adrp x0, library_counter
    ldr w0, [x0, :lo12:library_counter]
    ret
.size read_copy, .-read_copy
.section .note.GNU-stack,"",%progbits
