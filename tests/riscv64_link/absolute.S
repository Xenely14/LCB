/* An absolute 32-bit pointer cannot follow the load base of a 64-bit DSO. */
.data
local_value:
    .word 42
.globl bad_pointer
bad_pointer:
    .word local_value
.section .note.GNU-stack,"",@progbits
