.section .text.start,"ax",@progbits
.global _start
.type _start,@function
.extern dml_cpl3_smoke_main
_start:
    xorq %rbp, %rbp
    andq $-16, %rsp
    call dml_cpl3_smoke_main
    movl %eax, %edi
    movl $8, %eax
    int $0x80
1:
    cli
    hlt
    jmp 1b
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
