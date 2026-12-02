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
extern pros_thread_start_debug_thread
extern pros_thread_start_debug_base
extern pros_thread_start_debug_size
extern pros_thread_start_debug_rsp
thread_start_trampoline:
    ; r12 is intentionally reserved as the bootstrap thread pointer.
    mov rdi, r12
    ; Temporary QEMU diagnostics: capture the selected thread and stack
    ; fields before replacing the synthetic IRET stack cursor.
    mov [rel pros_thread_start_debug_thread], r12
    mov rax, [r12 + 328]
    mov [rel pros_thread_start_debug_base], rax
    mov rdx, [r12 + 336]
    mov [rel pros_thread_start_debug_size], rdx
    mov rsp, [r12 + 328]
    add rsp, [r12 + 336]
    mov [rel pros_thread_start_debug_rsp], rsp
    and rsp, -16
    call thread_bootstrap
    ud2

section .note.GNU-stack noalloc noexec nowrite progbits
