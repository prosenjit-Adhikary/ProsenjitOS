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
thread_start_trampoline:
    ; Interrupt-driven first run enters CPL0 with IF clear. Keep that guard
    ; until the selected thread's own guarded stack is installed; otherwise
    ; a pending AP timer could push an interrupt frame onto the transient
    ; scheduler/IRET stack before the first C entry.
    cli
    test r12, r12
    jz near .bad_initial_stack
    mov rax, [r12 + 336]          ; pros_thread.kernel_stack_base
    test rax, rax
    jz near .bad_initial_stack
    mov rcx, [r12 + 344]          ; pros_thread.kernel_stack_size
    test rcx, rcx
    jz near .bad_initial_stack
    add rax, rcx
    jc near .bad_initial_stack
    test rax, 0xF
    jnz near .bad_initial_stack
    mov rsp, rax
    mov rdi, r12
    ; STI defers maskable interrupt recognition through the following CALL,
    ; so its return address is first pushed onto the installed thread stack.
    sti
    call thread_bootstrap
    ud2
.bad_initial_stack:
    cli
.halt_bad_initial_stack:
    hlt
    jmp .halt_bad_initial_stack
section .note.GNU-stack noalloc noexec nowrite progbits
