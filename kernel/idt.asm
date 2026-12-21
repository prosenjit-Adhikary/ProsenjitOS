BITS 64

section .text
global idt_load
global isr_common
global isr128
global isr32
global isr_apic_timer
extern exception_dispatch
extern nmi_dispatch
extern syscall_dispatch
extern timer_dispatch
extern timer_should_preempt
extern thread_schedule_interrupt
extern thread_schedule_release_outgoing
extern kernel_timer_irq_eoi
extern apic_interrupt_dispatch
extern user_mode_exit_trampoline
extern paging_switch_kernel
extern kernel_cpu_get_kernel_stack
extern thread_schedule_release_pending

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
    and rsp, -16
    ; We are now on the interrupted thread's current stack. Release any
    ; previous outgoing owner only after this incoming thread has resumed.
    call thread_schedule_release_outgoing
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
    ; A parked idle frame may be returned unchanged. Do not release its
    ; outgoing stack reference until a genuinely different stack is selected.
    lea rdx, [rbx]
    cmp rax, rdx
    je .syscall_return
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
    iretq

.exit_to_kernel:
    ; INT 0x80 already performed the CPL3 -> CPL0 transition. Restore the
    ; kernel address space and use this CPU's private bootstrap stack.
    and rsp, -16
    call paging_switch_kernel
    and rsp, -16
    call kernel_cpu_get_kernel_stack
    test rax, rax
    jz .exit_to_kernel_hang
    mov rsp, rax
    and rsp, -16
    ; The current thread's old stack is no longer active; release its deferred
    ; CPU owner before entering the process-exit trampoline.
    call thread_schedule_release_pending
    jmp user_mode_exit_trampoline
.exit_to_kernel_hang:
    cli
    hlt
    jmp .exit_to_kernel_hang

; Dedicated fixed-vector LAPIC timer entry. Its frame matches the
; scheduler's complete 64-bit IRETQ ABI (GPRs, RIP, CS, RFLAGS, RSP, SS),
; with the synthetic vector/error pair preceding the GPR frame just like isr32.
; apic_interrupt_dispatch invokes the registered timer callback and sends
; the single LAPIC EOI before this path considers a context switch.
isr_apic_timer:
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
    push qword 0x40
    mov rbx, rsp
    and rsp, -16
    ; The incoming thread has run on this stack; retire the previous owner now.
    call thread_schedule_release_outgoing
    lea rdi, [rbx]
    call apic_interrupt_dispatch
    mov rsp, rbx
    and rsp, -16
    call timer_should_preempt
    mov rsp, rbx
    mov r12d, eax
    test r12d, r12d
    jz .lapic_timer_no_switch
    ; CPL3 scheduling remains gated until user-frame preemption is validated.
    test qword [rbx + 144], 3
    jnz .lapic_timer_no_switch
    lea rdi, [rbx + 16]
    mov esi, 1
    and rsp, -16
    call thread_schedule_interrupt
    mov rsp, rbx
    test rax, rax
    jz .lapic_timer_no_switch
    lea rdx, [rbx + 16]
    cmp rax, rdx
    je .lapic_timer_no_switch
    mov rsp, rax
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
    and rsp, -16
    ; This timer frame is on the currently executing (incoming) thread stack.
    call thread_schedule_release_outgoing
    lea rdi, [rbx + 16]
    and rsp, -16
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
    call kernel_timer_irq_eoi
    mov rsp, rbx
    test r12d, r12d
    jz .timer_no_switch
    ; CPL3 timer preemption remains explicitly gated off until user-thread
    ; launch and full user-frame scheduling tests are implemented.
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
    ; The current IRQ frame starts with vector, error, then saved RAX..R15.
    ; Skip exactly the two synthetic words; popping 24 bytes would discard
    ; saved RAX and shift every restored register/IRET field by one slot.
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
; Dedicated NMI entry: no diagnostic exception reporter, no locks, no I/O.
; IDT vector 2 selects IST1; the processor blocks NMI nesting until IRET.
global isr2
isr2:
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
    mov rbx, rsp
    and rsp, -16
    call nmi_dispatch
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
    iretq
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
    cld
    ; Preserve every interrupted GPR before entering C. This path also handles
    ; recoverable #GP faults from optional MSR probes, so returning with caller-
    ; saved registers clobbered would corrupt the interrupted kernel context.
    ; Stubs normalize the hardware frame to [vector, error, RIP, CS, RFLAGS...].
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

    ; The GPR prefix is 15 qwords; retain its base in callee-saved RBX and
    ; pass exception_dispatch the normalized vector/error/RIP frame.
    mov rbx, rsp
    and rsp, -16
    lea rdi, [rbx + 120]
    call exception_dispatch
    mov rsp, rbx

    ; Restore the exact interrupted register image, then discard vector/error.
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
    add rsp, 16
    iretq

; Read IA32_APIC_BASE only through this narrowly scoped helper. If RDMSR
; raises #GP, exception_dispatch recognizes the exact faulting RIP and resumes
; at the fixup below. RBX is callee-saved by the C ABI and holds the output ptr.
global pros_apic_rdmsr_safe
global pros_apic_rdmsr_fault_site
global pros_apic_rdmsr_fault_fixup
pros_apic_rdmsr_safe:
    push rbx
    mov rbx, rdi
    mov ecx, 0x1B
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


; LAPIC error and spurious vectors use a dedicated ABI-preserving path.
global isr254
global isr255
global apic_isr_common
extern apic_interrupt_dispatch
isr254:
    push qword 0
    push qword 254
    jmp apic_isr_common
isr255:
    push qword 0
    push qword 255
    jmp apic_isr_common

apic_isr_common:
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
    mov rbx, rsp
    and rsp, -16
    lea rdi, [rbx + 120]
    call apic_interrupt_dispatch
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
    add rsp, 16
    iretq

; Safely write IA32_APIC_BASE. Only the exact WRMSR instruction is eligible
; for #GP recovery; the C exception dispatcher preserves all other faults.
global pros_apic_wrmsr_safe
global pros_apic_wrmsr_fault_site
global pros_apic_wrmsr_fault_fixup
pros_apic_wrmsr_safe:
    mov ecx, 0x1B
    mov rax, rdi
    mov rdx, rdi
    shr rdx, 32
pros_apic_wrmsr_fault_site:
    wrmsr
    xor eax, eax
    ret

pros_apic_wrmsr_fault_fixup:
    mov eax, -1
    ret



; Generic fault-contained accessors for the x86-64 segment-base MSRs.
; C validates CPUID.MSR and restricts indices before reaching these routines.
; The exact RDMSR/WRMSR RIPs are recognized by exception_dispatch; only #GP
; at these instructions is redirected to the matching fixup.
global pros_x86_rdmsr_safe
global pros_x86_rdmsr_fault_site
global pros_x86_rdmsr_fault_fixup
pros_x86_rdmsr_safe:
    push rbx
    mov rbx, rsi
    mov ecx, edi
pros_x86_rdmsr_fault_site:
    rdmsr
    shl rdx, 32
    or rax, rdx
    mov [rbx], rax
    pop rbx
    xor eax, eax
    ret

pros_x86_rdmsr_fault_fixup:
    pop rbx
    mov eax, -1
    ret

global pros_x86_wrmsr_safe
global pros_x86_wrmsr_fault_site
global pros_x86_wrmsr_fault_fixup
pros_x86_wrmsr_safe:
    mov ecx, edi
    mov rax, rsi
    mov rdx, rsi
    shr rdx, 32
pros_x86_wrmsr_fault_site:
    wrmsr
    xor eax, eax
    ret

pros_x86_wrmsr_fault_fixup:
    mov eax, -1
    ret

; Generic fixed-delivery APIC vectors. The C dispatcher owns handler lookup and
; performs exactly one LAPIC EOI; 0x80 remains the existing syscall gate.
%assign apic_vector 0x40
%rep 0xA0
%if apic_vector != 0x80
global isr_apic_%+apic_vector
isr_apic_%+apic_vector:
    push qword 0
    push qword apic_vector
    jmp apic_isr_common
%endif
%assign apic_vector apic_vector + 1
%endrep

section .rodata
align 8
global apic_vector_stub_table
apic_vector_stub_table:
%assign apic_vector 0x40
%rep 0xA0
%if apic_vector == 0x80
    dq 0
%elif apic_vector == 0x40
    dq isr_apic_timer
%else
    dq isr_apic_%+apic_vector
%endif
%assign apic_vector apic_vector + 1
%endrep

section .note.GNU-stack noalloc noexec nowrite progbits
