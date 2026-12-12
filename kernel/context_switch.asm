bits 64
default rel

section .text
global thread_context_switch
global thread_start_trampoline

; RDI = previous thread, RSI = next thread.
; Save/restore the System V callee-saved register set and the interrupt-enable
; state for cooperative switches. The interrupt-driven path resumes through
; its complete IRET frame and does not use this routine.
;
; pros_thread.context.rsp is at offset 88; context.rflags is at offset 104.

thread_context_switch:
    test rdi, rdi
    jz .first_dispatch

    ; Preserve the outgoing IF/RFLAGS image before excluding interrupts.
    pushfq
    pop qword [rdi + 104]
    cli
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15
    mov [rdi + 88], rsp

    ; The outgoing thread now owns a cooperative stack continuation. Any
    ; previously saved IRET frame was consumed before reaching this C point.
    mov qword [rdi + 120], 0
    mov dword [rdi + 288], 0
    ; A thread that returned from its entry is DEAD, not a resumable
    ; cooperative continuation. Preserve NONE so it cannot be redispatched.
    cmp dword [rdi + 20], 4
    je .load_next
    mov dword [rdi + 112], 3
    jmp .load_next

.first_dispatch:
    cli

.load_next:
    ; Publish the cooperative restore decision at the actual assembly boundary.
    mov dword [rsi + 112], 3
    mov rsp, [rsi + 88]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    push qword [rsi + 104]
    popfq
    ret


extern thread_bootstrap
thread_start_trampoline:
    ; r12 is intentionally reserved as the bootstrap thread pointer.
    mov rdi, r12
    call thread_bootstrap
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
