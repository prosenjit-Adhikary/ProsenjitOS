bits 64
default rel

section .text
global thread_context_switch
global thread_start_trampoline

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
    ; struct pros_thread.context.rsp is byte offset 88 (compile-time asserted).
    mov [rdi + 88], rsp

.load_next:
    mov rsp, [rsi + 88]
    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx
    ret


extern thread_bootstrap
thread_start_trampoline:
    ; r12 is intentionally reserved as the bootstrap thread pointer.
    ; A first-run IRET frame is a control-transfer frame, not the thread's
    ; long-lived C stack. Rebase RSP from the owning thread's allocated stack
    ; so bootstrap never depends on the post-IRET stack cursor.
    mov rdi, r12
    mov rsp, [r12 + 336]       ; pros_thread.kernel_stack_base
    add rsp, [r12 + 344]      ; pros_thread.kernel_stack_size
    and rsp, -16
    call thread_bootstrap
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
