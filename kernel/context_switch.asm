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
thread_start_trampoline:
    ; The GS base is the executing CPU-local record; logical_id is its first
    ; dword. Keep one independent trace slot per AP so concurrent first-run
    ; failures can be diagnosed without serial output from interrupt context.
    mov eax, dword [gs:0]
    cmp eax, 64
    jae .bad_initial_stack
    imul rcx, rax, 48
    lea rdx, [rel kernel_smp_thread_start_trace]
    add rdx, rcx
    mov [rdx + 0], rsp
    mov [rdx + 8], r12
    mov qword [rdx + 40], 1       ; entry frame captured

    ; A first run may arrive from either a cooperative RET frame or an
    ; interrupt IRET frame. Validate and re-anchor execution on its owned
    ; guarded stack before the first C CALL.
    test r12, r12
    jz .bad_initial_stack
    mov rax, [r12 + 336]          ; pros_thread.kernel_stack_base
    mov [rdx + 16], rax
    mov qword [rdx + 40], 2       ; stack base captured
    test rax, rax
    jz .bad_initial_stack
    mov rcx, [r12 + 344]          ; pros_thread.kernel_stack_size
    mov [rdx + 24], rcx
    mov qword [rdx + 40], 3       ; stack size captured
    test rcx, rcx
    jz .bad_initial_stack
    add rax, rcx
    jc .bad_initial_stack
    mov [rdx + 32], rax
    mov qword [rdx + 40], 4       ; computed stack top captured
    test rax, 0xF
    jnz .bad_initial_stack
    mov rsp, rax
    mov qword [rdx + 40], 5       ; owned aligned RSP installed
    mov rdi, r12
    call thread_bootstrap
    ud2
.bad_initial_stack:
    cli
.halt_bad_initial_stack:
    hlt
    jmp .halt_bad_initial_stack

section .note.GNU-stack noalloc noexec nowrite progbits
