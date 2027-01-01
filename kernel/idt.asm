BITS 64

section .text
global idt_load
global isr_common
global isr128
global isr32
global isr33
global isr64
extern kernel_lapic_timer_dispatch
extern kernel_lapic_timer_should_preempt
extern exception_dispatch
extern nmi_dispatch
extern pros_smp_ipi_dispatch
extern pros_smp_ipi_take_reschedule
extern syscall_dispatch
extern thread_current_user_return_allowed
extern thread_park_current_if_user_return_denied
extern timer_dispatch
extern timer_should_preempt
extern thread_schedule_interrupt_deferred
extern thread_finish_switch
extern thread_switch_completion_stack_top
extern pic_eoi_master
extern pros_ps2_keyboard_irq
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
    ; A CPL3 syscall must enter C with the per-CPU kernel GS base active.
    test qword [rbx + 128], 3
    jz .syscall_gs_ready
    swapgs
.syscall_gs_ready:
    and rsp, -16
    lea rdi, [rbx]
    lea rsi, [rbx + 120]
    call syscall_dispatch
    mov rsp, rbx
    ; A syscall can itself trigger quarantine. Before a CPL3 IRET, apply the
    ; scheduler's exact runnable predicate and force a deferred schedule-out.
    test qword [rsp + 128], 3
    jz .syscall_return_admission_done
    and rsp, -16
    call thread_current_user_return_allowed
    mov rsp, rbx
    test eax, eax
    jnz .syscall_return_admission_done
    mov qword [rsp], 0xFFFFFFFFFFFFFF01
.syscall_return_admission_done:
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
    call thread_schedule_interrupt_deferred
    mov rsp, rbx
    test rax, rax
    jz .syscall_return
    ; If scheduling returned a CPL3 frame, prove it belongs to a currently
    ; admissible process. A failed switch may return the old frame pointer.
    mov r15, rax
    test qword [r15 + 128], 3
    jz .syscall_selected_frame_admitted
    and rsp, -16
    call thread_park_current_if_user_return_denied
    mov rsp, rbx
    mov rax, r15
.syscall_selected_frame_admitted:
    ; The internal YIELD sentinel is not a user-visible RAX result. Clear it
    ; in whichever saved USER frame the scheduler selected (including self).
    cmp qword [rax], 0xFFFFFFFFFFFFFF01
    jne .syscall_selected_frame_ready
    mov qword [rax], 0
.syscall_selected_frame_ready:
    ; A CPL3 frame may be in thread-owned storage, not on a kernel stack.
    ; Finish the handoff from the destination CPU-local RSP0 stack.
    mov r15, rax
    and rsp, -16
    call thread_switch_completion_stack_top
    test rax, rax
    jz thread_switch_halt
    mov rsp, rax
    and rsp, -16
    call thread_finish_switch
    mov rsp, r15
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
    ; RAX now belongs to the selected thread, not the syscall dispatcher.
    ; Never interpret a saved user register as the internal exit sentinel.
    jmp .syscall_iret_selected

.syscall_check_exit:
    cmp rax, 0xFFFFFFFFFFFFFF00
    je .exit_to_kernel
.syscall_iret_selected:
    ; The selected frame, not the interrupted frame, owns the return CPL.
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

isr64:
    cli
    cld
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
    push qword 64
    mov rbx, rsp
    ; Vector 0x40 is local to the LAPIC. Preserve GS semantics for CPL3.
    test qword [rbx + 144], 3
    jz .lapic_timer_gs_ready
    swapgs
.lapic_timer_gs_ready:
    and rsp, -16
    call kernel_lapic_timer_dispatch
    mov rsp, rbx
    and rsp, -16
    call kernel_lapic_timer_should_preempt
    mov rsp, rbx
    cmp eax, 1
    jne .lapic_timer_no_switch

    lea rdi, [rbx + 16]
    mov esi, 1
    test qword [rbx + 144], 3
    jz .lapic_timer_frame_kind_ready
    mov esi, 2
.lapic_timer_frame_kind_ready:
    and rsp, -16
    call thread_schedule_interrupt_deferred
    mov rsp, rbx
    test rax, rax
    jz .lapic_timer_no_switch
    lea rdx, [rbx + 16]
    cmp rax, rdx
    je .lapic_timer_no_switch

    ; The selected frame may be user-frame storage; release the old stack only
    ; after the RSP has moved to this CPU's dedicated completion stack.
    mov r15, rax
    and rsp, -16
    call thread_switch_completion_stack_top
    test rax, rax
    jz thread_switch_halt
    mov rsp, rax
    and rsp, -16
    call thread_finish_switch
    mov rsp, r15
    jmp .lapic_timer_restore_switched

.lapic_timer_no_switch:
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
    jz .lapic_timer_iret
    swapgs
.lapic_timer_iret:
    iretq

.lapic_timer_restore_switched:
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
    jz .lapic_timer_switched_iret
    swapgs
.lapic_timer_switched_iret:
    iretq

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
    ; Timer IRQs from CPL3 also need kernel GS while dispatching C handlers.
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
    ; The typed scheduler now accepts validated CPL3 frames. User IF is
    ; enabled only after two process-owned user frames and stacks are ready.
    lea rdi, [rbx + 16]
    ; Frame pointer skips vector/error; CS is 128 bytes into the GPR prefix.
    ; Timer IRQs can therefore preserve either CPL0 or CPL3 return state.
    mov esi, 1
    test qword [rbx + 144], 3
    jz .timer_frame_kind_ready
    mov esi, 2
.timer_frame_kind_ready:
    and rsp, -16
    call thread_schedule_interrupt_deferred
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
    ; The selected frame may be user-frame storage; finish from destination RSP0.
    mov r15, rax
    and rsp, -16
    call thread_switch_completion_stack_top
    test rax, rax
    jz thread_switch_halt
    mov rsp, rax
    and rsp, -16
    call thread_finish_switch
    mov rsp, r15
    jmp .timer_restore_switched

.timer_no_switch:
    ; The current IRQ frame starts with vector, error, then saved RAX..R15.
    ; Skip exactly the two synthetic words; do not discard saved RAX.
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

thread_switch_halt:
    cli
thread_switch_halt_loop:
    hlt
    jmp thread_switch_halt_loop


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
ISR_NO_ERROR 66

; LAPIC reschedule IPI. Its frame matches the timer ISR ABI so the ordinary
; typed interrupt scheduler can capture and replace the interrupted context.
global isr67
isr67:
    cli
    cld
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
    push qword 67
    mov rbx, rsp
    test qword [rbx + 144], 3
    jz .resched_gs_ready
    swapgs
.resched_gs_ready:
    and rsp, -16
    mov rdi, 67
    call pros_smp_ipi_dispatch
    mov rsp, rbx
    and rsp, -16
    call pros_smp_ipi_take_reschedule
    mov rsp, rbx
    cmp eax, 1
    jne .resched_no_switch

    lea rdi, [rbx + 16]
    mov esi, 1
    test qword [rbx + 144], 3
    jz .resched_frame_kind_ready
    mov esi, 2
.resched_frame_kind_ready:
    and rsp, -16
    call thread_schedule_interrupt_deferred
    mov rsp, rbx
    test rax, rax
    jz .resched_no_switch
    lea rdx, [rbx + 16]
    cmp rax, rdx
    je .resched_no_switch

    ; The scheduler selected a different thread. Release the previous stack
    ; only after moving to the new CPU-local RSP0.
    mov r15, rax
    and rsp, -16
    call thread_switch_completion_stack_top
    test rax, rax
    jz thread_switch_halt
    mov rsp, rax
    and rsp, -16
    call thread_finish_switch
    mov rsp, r15
    jmp .resched_restore_switched

.resched_no_switch:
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
    jz .resched_iret
    swapgs
.resched_iret:
    iretq

.resched_restore_switched:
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
    jz .resched_switched_iret
    swapgs
.resched_switched_iret:
    iretq

; PS/2 keyboard IRQ1 (PIC vector 0x21). Preserve the complete interrupted
; register state and align the temporary C-call stack independently.
isr33:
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
    mov rbx, rsp
    test qword [rbx + 128], 3
    jz .keyboard_gs_ready
    swapgs
.keyboard_gs_ready:
    and rsp, -16
    call pros_ps2_keyboard_irq
    mov rsp, rbx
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
    jz .keyboard_iret
    swapgs
.keyboard_iret:
    iretq


idt_load:
    lidt [rdi]
    ret

; Install one CPU's private GDT and TSS. The caller loads the matching private
; IDT immediately after this routine and initializes GS_BASE before admitting
; any interrupt or scheduler work on that CPU.
global pros_cpu_arch_load_private
pros_cpu_arch_load_private:
    lgdt [rdi]
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    push qword 0x08
    lea rax, [rel .private_cs_loaded]
    push rax
    retfq
.private_cs_loaded:
    mov ax, si
    ltr ax
    ret

isr_common:
    cli
    cld
    ; Preserve all GPRs; an NMI may interrupt either side of SWAPGS.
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
    mov r13d, dword [rbx + 144] ; interrupted CS/CPL
    mov r14, qword [rbx + 136] ; interrupted RIP

    ; Paranoid SWAPGS: saved CS alone is insufficient during the transition
    ; window. Classify the current GS base without dereferencing it.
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
    je .isr_nmi_dispatch
    ; Keep the APIC vectors ahead of the ordinary exception fallback.
    cmp qword [rbx + 120], 66
    je .isr_ipi_dispatch
    cmp qword [rbx + 120], 67
    je .isr_ipi_dispatch
    jmp .isr_exception_dispatch

.isr_nmi_dispatch:
    ; NMI path is deliberately lock-free and non-blocking.
    and rsp, -16
    call nmi_dispatch
    jmp .isr_restore

    ; Reserved LAPIC IPIs use the same paranoid-SWAPGS entry and must EOI
    ; before returning. The C dispatcher is deliberately non-blocking.
.isr_ipi_dispatch:
    mov rdi, qword [rbx + 120]
    and rsp, -16
    call pros_smp_ipi_dispatch
    jmp .isr_restore

.isr_exception_dispatch:
    and rsp, -16
    call exception_dispatch

.isr_restore:
    mov rsp, rbx
    ; Return to user swaps unconditionally. For a CPL0 transition-window NMI,
    ; restore the interrupted GS side only if the handler kept the same RIP.
    test qword [rbx + 144], 3
    jnz .isr_swapgs_return
    test r12d, r12d
    jz .isr_no_swapgs
    test r13d, 3
    jnz .isr_no_swapgs
    cmp qword [rbx + 136], r14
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

; Fault-contained MSR helpers. Production APIC callers use index 0x1B;
; the boot self-test uses a reserved index to exercise both exact #GP fixups.
; RDMSR preserves callee-saved RBX across both success and fault paths.
global pros_apic_rdmsr_safe
global pros_apic_rdmsr_fault_site
global pros_apic_rdmsr_fault_fixup
pros_apic_rdmsr_safe:
    push rbx
    mov rbx, rsi
    mov ecx, edi
pros_apic_rdmsr_fault_site:
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbx], rax
    pop rbx
    xor eax, eax
    ret
pros_apic_rdmsr_fault_fixup:
    pop rbx
    mov eax, -1
    ret

; WRMSR uses only caller-saved registers and has its own exact #GP fixup.
global pros_apic_wrmsr_safe
global pros_apic_wrmsr_fault_site
global pros_apic_wrmsr_fault_fixup
pros_apic_wrmsr_safe:
    mov ecx, edi
    mov rax, rsi
    mov rdx, rsi
    shr rdx, 32
pros_apic_wrmsr_fault_site:
    wrmsr
    xor eax, eax
    ret
pros_apic_wrmsr_fault_fixup:
    mov eax, -1
    ret

section .note.GNU-stack noalloc noexec nowrite progbits
