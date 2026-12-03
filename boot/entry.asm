BITS 32

section .text
global _start
global enter_user_mode_frame
global user_mode_exit_trampoline
global cpu_load_tss
global stack_top
extern kernel_main
extern cpu_security_init
extern user_mode_test_complete
extern paging_switch_kernel

_start:
    cli
    cld

    ; GRUB supplies:
    ; EAX = Multiboot2 boot magic
    ; EBX = Multiboot2 information structure address
    mov [boot_magic], eax
    mov [boot_info], ebx

    ; Temporary bootstrap stack.
    mov esp, stack_top

    ; Build a minimal identity-mapped 64-bit page table:
    ; 0..1 GiB using 2 MiB pages.
    mov edi, page_tables
    xor eax, eax
    mov ecx, (4096 * 5) / 4
    rep stosd

    ; PML4[0] -> PDPT
    mov eax, pdpt
    or eax, 0x003
    mov [pml4 + 0], eax

    ; PDPT[0] -> page directory
    mov eax, page_directory
    or eax, 0x003
    mov [pdpt + 0], eax

    ; Fill 512 PDEs, each mapping 2 MiB.
    mov edi, page_directory
    mov eax, 0x00000083       ; present + writable + 2 MiB page
    mov ecx, 512
.fill_pd:
    mov [edi], eax
    add eax, 0x00200000
    add edi, 8
    loop .fill_pd

    ; Enable PAE.
    mov eax, cr4
    or eax, (1 << 5)
    mov cr4, eax

    ; Load PML4.
    mov eax, pml4
    mov cr3, eax

    ; Load the kernel GDT while still in legacy 32-bit protected mode.
    ; Do this before enabling IA-32e paging so the descriptor-table operand
    ; is interpreted with the intended 32-bit absolute address semantics.
    lgdt [gdt64.pointer]

    ; Enable long mode in EFER.
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1 << 8)          ; LME
    wrmsr

    ; Enable paging and enter the 64-bit code segment.
    mov eax, cr0
    or eax, (1 << 31)
    mov cr0, eax
    jmp gdt64.code:long_mode_entry

BITS 64
long_mode_entry:
    mov ax, gdt64.data
    mov ds, ax
    mov es, ax
    mov ss, ax

    mov rsp, stack_top

    ; Enable CPU memory-protection features that are safe at this stage.
    call cpu_security_init
    test eax, eax
    jz security_halt

    ; Capture the boot CPU's physical-address capability before any
    ; firmware-supplied physical ranges are parsed. Preserve the raw CPUID
    ; values for the C decoder; do not assume a 52-bit implementation.
    mov eax, 0x80000000
    xor ecx, ecx
    cpuid
    mov [boot_max_extended_leaf], eax
    mov dword [boot_leaf8_eax], 0
    cmp eax, 0x80000008
    jb .maxphyaddr_leaf1
    mov eax, 0x80000008
    xor ecx, ecx
    cpuid
    mov [boot_leaf8_eax], eax
.maxphyaddr_leaf1:
    mov eax, 1
    xor ecx, ecx
    cpuid
    mov [boot_leaf1_edx], edx

    ; System V x86-64 ABI: RDI, RSI, RDX, RCX, R8D.
    mov edi, [boot_magic]
    mov esi, [boot_info]
    mov edx, [boot_max_extended_leaf]
    mov ecx, [boot_leaf8_eax]
    mov r8d, [boot_leaf1_edx]

    call kernel_main

.halt:
    cli
    hlt
    jmp .halt

; Enter CPL3 using the complete, validated 20-qword frame built by C.
; RDI points at rax..r15, RIP, CS, RFLAGS, user RSP and user SS.
enter_user_mode_frame:
    cli
    mov cx, gdt64.user_data + 3
    mov ds, cx
    mov es, cx
    mov rsp, rdi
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

user_mode_exit_trampoline:
    ; This entry is reached only after CPL3 has already transitioned to
    ; CPL0 through INT 0x80 or an exception path. Restore the canonical
    ; kernel CR3/stack before touching kernel-only state.
    mov rsp, stack_top
    call paging_switch_kernel
    call user_mode_test_complete
.user_halt:
    jmp .user_halt

cpu_security_init:
    xor eax, eax

    ; Enable CR0.WP so supervisor writes obey read-only page permissions.
    mov rax, cr0
    or rax, (1 << 16)
    mov cr0, rax

    ; Enable EFER.NXE when the CPU advertises NX support.
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb .no_nx
    mov eax, 0x80000001
    cpuid
    test edx, (1 << 20)
    jz .no_nx
    mov ecx, 0xC0000080
    rdmsr
    or eax, (1 << 11)
    wrmsr
    ; Initialize RSP0 to the bootstrap stack; the scheduler replaces it with the selected thread's owned kernel stack.
    mov rax, tss64
    mov word [gdt64 + gdt64.tss_low + 0], 103
    mov word [gdt64 + gdt64.tss_low + 2], ax
    mov rdx, rax
    shr rdx, 16
    mov word [gdt64 + gdt64.tss_low + 4], dx
    mov byte [gdt64 + gdt64.tss_low + 5], 0x89
    mov byte [gdt64 + gdt64.tss_low + 6], 0x00
    mov rdx, rax
    shr rdx, 32
    mov byte [gdt64 + gdt64.tss_low + 7], dl
    mov dword [gdt64 + gdt64.tss_low + 8], edx
    mov dword [gdt64 + gdt64.tss_high], 0
    mov rax, stack_top
    mov [tss64 + 4], rax
    ; Dedicated IST stacks make double-fault/page-fault diagnostics independent
    ; of the current task stack.
    mov rax, ist1_stack_top
    mov [tss64 + 36], rax
    mov rax, ist2_stack_top
    mov [tss64 + 44], rax
    mov rax, ist3_stack_top
    mov [tss64 + 52], rax
    ; Disable the TSS I/O-permission bitmap explicitly.
    mov word [tss64 + 102], 104
    ; TSS descriptor is prepared here; LTR is performed after the IDT is live.
    mov eax, 1
    ret

.no_nx:
    ; The paging layer relies on NX bits for W^X. Do not continue booting
    ; without CPU NX support because setting XD would be a reserved-bit fault.
    xor eax, eax
    ret

security_halt:
    cli
.halt_security:
    hlt
    jmp .halt_security

cpu_load_tss:
    ; Load the GDT again immediately before LTR so GDTR is known-good.
    lgdt [gdt64.pointer]
    mov ax, gdt64.tss_low
    ltr ax
    ret

; Update the privilege-transition stack for the currently selected thread.
; RDI must be a non-zero, 16-byte-aligned supervisor stack top.
; C validates thread ownership, address range, and alignment before calling this routine.
global cpu_set_kernel_stack
cpu_set_kernel_stack:
    test rdi, rdi
    jz .bad_kernel_stack
    test rdi, 0xF
    jnz .bad_kernel_stack
    mov [tss64 + 4], rdi
    xor eax, eax
    ret
.bad_kernel_stack:
    mov eax, -1
    ret

global cpu_get_kernel_stack
cpu_get_kernel_stack:
    mov rax, [tss64 + 4]
    ret

section .user_text
align 16
global user_test_entry
user_test_entry:
    ; Preserve the initial IPC capability before exercising syscall arguments.
    mov r12, rdi

    ; Write a marker through the isolated user mapping.
    mov rdx, 0x0000008000001000
    mov r14, rdx
    mov byte [rdx], 0x5A

    ; Exercise the shared user/kernel ABI and verify the return value.
    mov rax, 1
    int 0x80
    cmp rax, 0x0000000000010000
    jne .user_halt

    ; Unknown syscall numbers must fail closed with ENOSYS.
    mov rax, 0x7FFF
    int 0x80
    cmp rax, -38                  ; PROSENJIT_SYSCALL_ENOSYS
    jne .user_halt

    ; Zero requested rights must never manufacture a capability.
    mov rax, 4
    mov rdi, r12
    xor rsi, rsi
    int 0x80
    cmp rax, -13                  ; PROSENJIT_SYSCALL_EPERM
    jne .user_halt

    ; Invalid/unknown capability rights must be rejected before authorization.
    mov rax, 4
    mov rdi, r12
    mov rsi, 0x8000000000000000
    int 0x80
    cmp rax, 0xFFFFFFFFFFFFFFF3 ; PROSENJIT_SYSCALL_EPERM
    jne .user_halt

    ; A zero handle is never a valid capability.
    mov rax, 4
    xor rdi, rdi
    mov rsi, 1
    int 0x80
    cmp rax, 0xFFFFFFFFFFFFFFF3 ; PROSENJIT_SYSCALL_EPERM
    jne .user_halt

    ; Capability duplication must attenuate authority:
    ; READ succeeds, while EXECUTE must be rejected because the source
    ; handle does not carry EXECUTE. Do not request ADMIN here: a denied
    ; ADMIN authorization is intentionally a quarantine decision, which
    ; would terminate the limited test process before the remaining IPC
    ; ABI checks can run.
    mov rax, 4
    mov rdi, r12
    mov rsi, 1                  ; PROSENJIT_CAP_READ
    int 0x80
    ; Handles are bounded generation/slot values. Any non-zero upper
    ; 32 bits means the syscall returned an ABI error, not a handle.
    ; Check the upper 32 bits separately because TEST has no imm64 form.
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .user_halt
    test rax, rax
    jz .user_halt

    mov r13, rax
    mov rax, 4
    mov rdi, r12
    mov rsi, 4                  ; PROSENJIT_CAP_EXECUTE
    int 0x80
    cmp rax, 0xFFFFFFFFFFFFFFF3 ; PROSENJIT_SYSCALL_EPERM
    jne .user_halt

    ; The channel starts empty. This receive must block in CPL3 until
    ; the separate kernel sender publishes WAKE, then resume through the
    ; per-thread saved frame and real IRETQ path.
    mov rax, 6
    mov rdi, r12
    lea rsi, [r14 + 32]
    mov rdx, 64
    lea rcx, [r14 + 16]
    int 0x80
    cmp rax, 4
    jne .user_halt
    cmp dword [r14 + 16], 4
    jne .user_halt
    cmp byte [r14 + 32], 'W'
    jne .user_halt
    cmp byte [r14 + 33], 'A'
    jne .user_halt
    cmp byte [r14 + 34], 'K'
    jne .user_halt
    cmp byte [r14 + 35], 'E'
    jne .user_halt

    ; Close the duplicated READ-only capability.
    mov rdi, r13
    mov rax, 3
    int 0x80
    test rax, rax
    jnz .user_halt

    ; Close the original READ|DUP capability.
    mov rdi, r12
    mov rax, 3
    int 0x80
    test rax, rax
    jnz .user_halt

    ; The original handle is now stale. Exercise both syscall failure
    ; paths explicitly so an invalid handle can never be reused as a live one.
    mov rax, 4
    mov rdi, r12
    mov rsi, 1                  ; PROSENJIT_CAP_READ
    int 0x80
    cmp rax, 0xFFFFFFFFFFFFFFF3 ; PROSENJIT_SYSCALL_EPERM
    jne .user_halt

    mov rdi, r12
    mov rax, 3
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF6
    cmp rax, rbx
    jne .user_halt

    ; Ask the kernel to finish the CPL3 test. The kernel validates the
    ; caller privilege and user mapping before returning to its trampoline.
    mov rax, 2
    int 0x80
.user_halt:
    jmp .user_halt


; Minimal real spawned-process entry used by the Phase 1 lifecycle gate.
; It proves CPL3 execution with a normal syscall, then exits through the
; scheduler path rather than the boot-only USER_TEST_COMPLETE trampoline.
align 16
global user_spawn_preempt_spin_begin
global user_spawn_preempt_spin_end
global user_spawn_lifecycle_test_entry
user_spawn_lifecycle_test_entry:
    mov rax, 1                  ; PROSENJIT_SYS_GET_VERSION
    int 0x80
    cmp rax, 0x0000000000010000
    jne user_spawn_test_halt

    ; Stay in ring 3 long enough for PIT preemption to save this exact
    ; user frame, run the kernel reaper worker, and later resume this loop.
    mov ecx, 0x00400000
user_spawn_preempt_spin_begin:
user_spawn_preempt_spin_loop:
    pause
    dec ecx
    jnz user_spawn_preempt_spin_loop
user_spawn_preempt_spin_end:
    mov rdi, 37                 ; exit status observed by parent wait/reap
    mov rax, 8                  ; PROSENJIT_SYS_PROCESS_EXIT
    int 0x80
user_spawn_test_halt:
    pause
    jmp user_spawn_test_halt

section .data
align 8
gdt64:
    dq 0
.code equ $ - gdt64
    dq 0x00AF9A000000FFFF
.data equ $ - gdt64
    dq 0x00CF92000000FFFF
.user_code equ $ - gdt64
    dq 0x00AFFA000000FFFF
.user_data equ $ - gdt64
    dq 0x00CFF2000000FFFF
.tss_low equ $ - gdt64
    dq 0
.tss_high equ $ - gdt64
    dq 0
.pointer:
    dw $ - gdt64 - 1
    dq gdt64

section .bss
align 4096
page_tables:
pml4:           resb 4096
pdpt:           resb 4096
page_directory: resb 4096
                resb 4096
                resb 4096

align 16
global stack_bottom
global stack_top
stack_bottom:
    ; kernel_main and NTFS mutation tests can nest a large test frame with
    ; a 64 KiB MFT-record scratch buffer. Keep enough headroom for compiler
    ; stack probing so the bootstrap stack cannot underflow into unmapped RAM.
    resb 131072
stack_top:

align 16
global ist1_stack_bottom
global ist1_stack_top
ist1_stack_bottom:
    resb 8192
ist1_stack_top:

align 16
global ist2_stack_bottom
global ist2_stack_top
ist2_stack_bottom:
    resb 8192
ist2_stack_top:

align 16
global ist3_stack_bottom
global ist3_stack_top
ist3_stack_bottom:
    resb 8192
ist3_stack_top:

align 16
tss64:
    resb 104
boot_magic:              resd 1
boot_info:               resd 1
boot_max_extended_leaf:  resd 1
boot_leaf8_eax:          resd 1
boot_leaf1_edx:          resd 1

section .note.GNU-stack noalloc noexec nowrite progbits
