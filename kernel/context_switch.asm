bits 64
default rel

section .text
global thread_context_switch
global thread_start_trampoline
extern thread_schedule_release_outgoing
extern thread_schedule_release_exit
extern kernel_cpu_get_kernel_stack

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
    ; pros_thread.context.rsp is at byte offset 88 (context starts at 40,
    ; and pros_cpu_context.rsp is its seventh qword). Keep this in sync with
    ; the compile-time ABI assertion in kernel/include/thread.h.
    mov [rdi + 88], rsp

.load_next:
    mov rsp, [rsi + 88]
    ; The incoming stack is now active; it is finally safe to release the
    ; outgoing CPU execution reference (which may protect its old stack).
    mov rbx, rsp
    and rsp, -16
    call thread_schedule_release_outgoing
    mov rsp, rbx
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
    ; The scheduler enters with IF=0 so no timer can interrupt before the
    ; thread-owned stack is installed. context.rsp is at thread offset 88.
    mov rdi, r12
    mov rsp, [r12 + 88]
    and rsp, -16
    sti
    call thread_bootstrap
    ud2

; Switch away from a completed thread's stack before dropping its CPU owner.
; The caller has set TSS.RSP0 to the per-CPU bootstrap stack and cleared
; current_thread. The old stack may be reclaimed after the reference drops.
global thread_exit_to_bootstrap_stack
thread_exit_to_bootstrap_stack:
    mov r12, rdi
    ; Entry from C has RSP%16=8; align before calling another C function.
    and rsp, -16
    call kernel_cpu_get_kernel_stack
    test rax, rax
    jz .exit_hang
    mov rsp, rax
    and rsp, -16
    mov rdi, r12
    call thread_schedule_release_exit
.exit_hang:
    sti
    hlt
    jmp .exit_hang

section .note.GNU-stack noalloc noexec nowrite progbits
