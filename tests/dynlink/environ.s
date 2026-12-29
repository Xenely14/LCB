.text
.globl copy_probe
.type copy_probe,@function
copy_probe:
    xorl %eax, %eax
    cmpq $0, environ(%rip)
    setne %al
    ret
.size copy_probe, .-copy_probe
.section .note.GNU-stack,"",@progbits
