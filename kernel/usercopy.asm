BITS 64

%include "kernel/include/cpu_local_offsets.inc"

section .text
global copy_from_user_asm
global copy_to_user_asm

copy_from_user_asm:
    test rdx, rdx
    jz .from_success
    pushfq
    cli
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 1
    lea rax, [rel .from_fault]
    mov [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], rax
.from_loop:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec rdx
    jnz .from_loop
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 0
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], 0
    popfq
    xor eax, eax
    ret
.from_success:
    xor eax, eax
    ret
.from_fault:
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 0
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], 0
    popfq
    mov rax, -1
    ret

copy_to_user_asm:
    test rdx, rdx
    jz .to_success
    pushfq
    cli
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 1
    lea rax, [rel .to_fault]
    mov [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], rax
.to_loop:
    mov al, [rsi]
    mov [rdi], al
    inc rsi
    inc rdi
    dec rdx
    jnz .to_loop
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 0
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], 0
    popfq
    xor eax, eax
    ret
.to_success:
    xor eax, eax
    ret
.to_fault:
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_ACTIVE_OFFSET], 0
    mov qword [gs:PROS_CPU_LOCAL_USERCOPY_FAULT_RIP_OFFSET], 0
    popfq
    mov rax, -1
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
