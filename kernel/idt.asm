BITS 64

section .text
global idt_load
global isr_common
global isr128
global isr32
extern exception_dispatch
extern nmi_dispatch
extern syscall_dispatch
extern timer_dispatch
extern timer_should_preempt
extern thread_schedule_interrupt
extern pic_eoi_master
extern user_mode_exit_trampoline
extern paging_switch_kernel
extern stack_top

isr128:
    cli
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax
    ; Keep the saved GPR frame in RBX and align the temporary C stack.
    ; CPL3 RSP0 is 16-byte aligned, but this also makes an accidental CPL0
    ; invocation ABI-safe without changing the saved interrupt-frame address.
    mov rbx, rsp
    ; INT 0x80 may arrive from CPL3 or from a kernel selftest.
    test qword [rbx + 128], 3
    jz .syscall_gs_ready
    swapgs
.syscall_gs_ready:
    and rsp, -16
    lea rdi, [rbx]
    lea rsi, [rbx + 120]
    call syscall_dispatch
    mov rsp, rbx
    cmp qword [rsp], 0xFFFFFFFFFFFFFF01
    jne .syscall_return
    and rsp, -16
    lea rdi, [rbx]
    ; Scheduler frame kind: USER=2 when the saved IRET CS has CPL3,
    ; otherwise KERNEL=1. The C ABI receives the enum in ESI.
    mov esi, 1
    test qword [rbx + 128], 3
    jz .syscall_frame_kind_ready
    mov esi, 2
.syscall_frame_kind_ready:
    call thread_schedule_interrupt
    mov rsp, rbx
    test rax, rax
    jz .syscall_return
    mov rsp, rax
    jmp .syscall_restore_switched

.syscall_return:
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    jmp .syscall_check_exit

.syscall_restore_switched:
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15

.syscall_check_exit:
    cmp rax, 0xFFFFFFFFFFFFFF00
    je .exit_to_kernel
    ; The selected return frame, not the interrupted frame, decides SWAPGS.
    test qword [rsp + 8], 3
    jz .syscall_iret
    swapgs
.syscall_iret:
    iretq

.exit_to_kernel:
    ; INT 0x80 already performed the CPL3 -> CPL0 transition. Restore the
    ; kernel address space before entering supervisor-only kernel text.
    call paging_switch_kernel
    mov rsp, stack_top
    jmp user_mode_exit_trampoline

isr32:
    cli
    ; IRQ0 is a returning interrupt, so preserve the complete general
    ; register state before entering C code. This is the minimum safe
    ; foundation for later timer-driven context switching.
    ; Build pros_interrupt_frame in memory order:
    ; rax..r15, vector, error_code, then the CPU iret frame.
    push r15
    push r14
    push r13
    push r12
    push r11
    push r10
    push r9
    push r8
    push rbp
    push rdi
    push rsi
    push rdx
    push rcx
    push rbx
    push rax
    push qword 0
    push qword 32
    ; Interrupts may arrive at arbitrary instruction boundaries, so the
    ; interrupted RSP alignment is not a valid C-call alignment guarantee.
    ; RBX is safe as a temporary because its interrupted value is already
    ; saved in the frame and the C ABI preserves RBX across every call.
    mov rbx, rsp
    ; A timer IRQ from CPL3 must enter with the per-CPU GS base active.
    test qword [rbx + 144], 3
    jz .timer_gs_ready
    swapgs
.timer_gs_ready:
    and rsp, -16
    lea rdi, [rbx + 16]
    call timer_dispatch
    mov rsp, rbx
    and rsp, -16
    call timer_should_preempt
    mov rsp, rbx
    ; Keep the decision across the PIC EOI call (EAX is caller-saved).
    mov r12d, eax

    ; Complete the PIC IRQ before the scheduler can enter its interruptible
    ; idle loop. IF is still clear, so acknowledging early cannot nest an IRQ.
    and rsp, -16
    call pic_eoi_master
    mov rsp, rbx
    test r12d, r12d
    jz .timer_no_switch
    ; CPL3 timer preemption remains gated off until two live user threads and
    ; real timer-driven preemption acceptance tests pass.
    test qword [rbx + 144], 3
    jnz .timer_no_switch
    lea rdi, [rbx + 16]
    ; Frame pointer skips vector/error; CS is 128 bytes into the GPR prefix.
    ; Timer IRQs can therefore preserve either CPL0 or CPL3 return state.
    mov esi, 1
    test qword [rbx + 144], 3
    jz .timer_frame_kind_ready
    mov esi, 2
.timer_frame_kind_ready:
    and rsp, -16
    call thread_schedule_interrupt
    mov rsp, rbx
    test rax, rax
    jz .timer_no_switch

    ; Returning the original IRQ frame means no context switch occurred.
    ; That frame still has vector/error immediately before RAX, so it must
    ; use .timer_no_switch to discard those two words before IRET.
    lea rdx, [rbx + 16]
    cmp rax, rdx
    je .timer_no_switch

    ; A switched thread supplies a saved pros_interrupt_frame whose layout
    ; is RAX..R15, RIP, CS, RFLAGS. It has no synthetic vector/error pair.
    mov rsp, rax
    jmp .timer_restore_switched

.timer_no_switch:
    ; The current IRQ frame starts with vector/error, followed by saved RAX.
    ; Skip exactly the two synthetic words; preserve every interrupted GPR.
    add rsp, 16
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    test qword [rsp + 8], 3
    jz .timer_no_switch_iret
    swapgs
.timer_no_switch_iret:
    iretq

.timer_restore_switched:
    pop rax
    pop rbx
    pop rcx
    pop rdx
    pop rsi
    pop rdi
    pop rbp
    pop r8
    pop r9
    pop r10
    pop r11
    pop r12
    pop r13
    pop r14
    pop r15
    test qword [rsp + 8], 3
    jz .timer_switched_iret
    swapgs
.timer_switched_iret:
    iretq

%macro ISR_NO_ERROR 1
global isr%1
isr%1:
    push qword 0
    push qword %1
    jmp isr_common
%endmacro

%macro ISR_WITH_ERROR 1
global isr%1
isr%1:
    push qword %1
    jmp isr_common
%endmacro

ISR_NO_ERROR 0
ISR_NO_ERROR 1
ISR_NO_ERROR 2
ISR_NO_ERROR 3
ISR_NO_ERROR 4
ISR_NO_ERROR 5
ISR_NO_ERROR 6
ISR_NO_ERROR 7
ISR_WITH_ERROR 8
ISR_NO_ERROR 9
ISR_WITH_ERROR 10
ISR_WITH_ERROR 11
ISR_WITH_ERROR 12
ISR_WITH_ERROR 13
ISR_WITH_ERROR 14
ISR_NO_ERROR 15
ISR_NO_ERROR 16
ISR_WITH_ERROR 17
ISR_NO_ERROR 18
ISR_NO_ERROR 19
ISR_NO_ERROR 20
ISR_NO_ERROR 21
ISR_NO_ERROR 22
ISR_NO_ERROR 23
ISR_NO_ERROR 24
ISR_NO_ERROR 25
ISR_NO_ERROR 26
ISR_NO_ERROR 27
ISR_NO_ERROR 28
ISR_NO_ERROR 29
ISR_NO_ERROR 30
ISR_NO_ERROR 31

idt_load:
    lidt [rdi]
    ret

isr_common:
    cli
    ; Preserve every GPR: exception and NMI entry may interrupt arbitrary
    ; kernel/user instructions and must return with the exact register state.
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rbx, rsp
    mov r13d, dword [rbx + 144] ; preserve interrupted CPL across handler changes
    mov r14, qword [rbx + 136] ; preserve interrupted RIP for transition-window recovery

    ; Paranoid SWAPGS: an exception/NMI can arrive in either half of the
    ; privilege-transition window, where saved CS alone is insufficient.
    mov ecx, 0xC0000101
    rdmsr
    shl rdx, 32
    or rax, rdx
    test rax, rax
    jz .isr_swapgs
    cmp rax, 0x00100000
    jb .isr_invalid_gs
    cmp rax, 0x40000000
    jb .isr_kernel_gs
    mov rdx, 0x0000800000000000
    cmp rax, rdx
    jb .isr_swapgs
    mov rdx, 0xFFFF800000000000
    cmp rax, rdx
    jae .isr_kernel_gs
.isr_invalid_gs:
    cli
.isr_invalid_gs_halt:
    hlt
    jmp .isr_invalid_gs_halt
.isr_kernel_gs:
    xor r12d, r12d
    jmp .isr_dispatch
.isr_swapgs:
    swapgs
    mov r12d, 1

.isr_dispatch:
    lea rdi, [rbx + 120]
    cmp qword [rbx + 120], 2
    jne .isr_exception_dispatch
    ; NMI dispatch is intentionally lock-free and non-blocking.
    and rsp, -16
    call nmi_dispatch
    jmp .isr_restore

.isr_exception_dispatch:
    and rsp, -16
    call exception_dispatch

.isr_restore:
    mov rsp, rbx
    ; Return to user always needs the kernel->user swap. If entry swapped
    ; from a CPL0 transition window, restore that interrupted intermediate
    ; state only when the handler returns to the same CPL0 frame. A user fault
    ; redirected to a kernel trampoline must keep kernel GS active.
    test qword [rbx + 144], 3
    jnz .isr_swapgs_return
    test r12d, r12d
    jz .isr_no_swapgs
    test r13d, 3
    jnz .isr_no_swapgs
    ; Restore a CPL0->CPL0 transition only if the handler kept the original
    ; instruction. If it redirected to a kernel trampoline, retain kernel GS.
    mov rax, qword [rbx + 136]
    cmp rax, r14
    jne .isr_no_swapgs
.isr_swapgs_return:
    swapgs
.isr_no_swapgs:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16
    iretq

section .note.GNU-stack noalloc noexec nowrite progbits
