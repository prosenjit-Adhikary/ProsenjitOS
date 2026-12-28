bits 64
default rel

section .text
global thread_context_switch
global thread_start_trampoline
extern thread_finish_switch

; RDI = previous thread, RSI = next thread.
; Save/restore the System V callee-saved register set on each thread's
; kernel stack. The CALL return address remains on the active stack, so RET
; resumes execution in the selected thread.

thread_context_switch:
    test rdi, rdi
    jz .load_next

    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi + 88], rsp

.load_next:
    mov rsp, [rsi + 88]
    ; RSP is on the destination stack: outgoing stack can now be released.
    sub rsp, 8
    call thread_finish_switch
    add rsp, 8
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret


extern thread_bootstrap
extern kernel_smp_thread_start_trace
extern kernel_smp_thread_start_trace_next
thread_start_trampoline:
    ; First-run entry is CPL0 and may have an interrupt-frame RSP that is
    ; transient. Disable maskable interrupts and capture RSP/R12 before any
    ; thread-pointer or GS-relative memory access.
    cli
    mov eax, 1
    lock xadd dword [rel kernel_smp_thread_start_trace_next], eax
    cmp eax, 64
    jae near .bad_initial_stack
    imul rcx, rax, 56             ; seven qwords per invocation record
    lea r8, [rel kernel_smp_thread_start_trace]
    add r8, rcx
    mov [r8 + 0], rsp             ; entry RSP
    mov [r8 + 8], r12             ; raw thread pointer
    mov qword [r8 + 40], 1        ; entry registers captured

    ; This MSR read does not depend on the active GS segment base.
    mov ecx, 0xC0000101           ; IA32_GS_BASE
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [r8 + 48], rax            ; active GS_BASE
    mov qword [r8 + 40], 2        ; GS_BASE captured

    test r12, r12
    jz near .bad_initial_stack
    mov rax, [r12 + 336]          ; pros_thread.kernel_stack_base
    mov [r8 + 16], rax
    mov qword [r8 + 40], 3        ; stack base captured
    test rax, rax
    jz near .bad_initial_stack
    mov rcx, [r12 + 344]          ; pros_thread.kernel_stack_size
    mov [r8 + 24], rcx
    mov qword [r8 + 40], 4        ; stack size captured
    test rcx, rcx
    jz near .bad_initial_stack
    add rax, rcx
    jc near .bad_initial_stack
    mov [r8 + 32], rax
    mov qword [r8 + 40], 5        ; computed stack top captured
    test rax, 0xF
    jnz near .bad_initial_stack
    mov rsp, rax
    mov qword [r8 + 40], 6        ; owned aligned RSP installed
    mov rdi, r12
    sti
    call thread_bootstrap
    ud2
.bad_initial_stack:
    cli
.halt_bad_initial_stack:
    hlt
    jmp .halt_bad_initial_stack
section .note.GNU-stack noalloc noexec nowrite progbits
