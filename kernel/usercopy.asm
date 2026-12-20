BITS 64

section .text
global copy_from_user_asm
global copy_to_user_asm

copy_from_user_asm:
    test rdx, rdx
    jz .from_success
    test rcx, rcx
    jz .from_fail
    test r8, r8
    jz .from_fail
    pushfq
    cli
    lea rax, [rel .from_fault]
    mov [r8], rax
    mov qword [rcx], 1
.from_loop:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec rdx
    jnz .from_loop
    mov qword [rcx], 0
    mov qword [r8], 0
    popfq
    xor eax, eax
    ret
.from_success:
    xor eax, eax
    ret
.from_fault:
    mov qword [rcx], 0
    mov qword [r8], 0
    popfq
    mov rax, -1
    ret
.from_fail:
    mov rax, -1
    ret

copy_to_user_asm:
    test rdx, rdx
    jz .to_success
    test rcx, rcx
    jz .to_fail
    test r8, r8
    jz .to_fail
    pushfq
    cli
    lea rax, [rel .to_fault]
    mov [r8], rax
    mov qword [rcx], 1
.to_loop:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec rdx
    jnz .to_loop
    mov qword [rcx], 0
    mov qword [r8], 0
    popfq
    xor eax, eax
    ret
.to_success:
    xor eax, eax
    ret
.to_fault:
    mov qword [rcx], 0
    mov qword [r8], 0
    popfq
    mov rax, -1
    ret
.to_fail:
    mov rax, -1
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
