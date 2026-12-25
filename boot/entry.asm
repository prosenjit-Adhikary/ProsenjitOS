BITS 32

section .text
global _start
global enter_user_mode
global user_mode_exit_trampoline
global user_mode_exit_idle_safe
global user_mode_exit_idle_wait
global cpu_load_tss
global stack_top
extern kernel_main
extern cpu_security_init
extern user_mode_test_complete
extern paging_switch_kernel
extern __kernel_bss_start
extern __kernel_bss_end

_start:
    cli
    cld

    ; Preserve the bootloader handoff registers while establishing the
    ; C/assembly zero-initialized-storage contract for both ELF and raw BIOS
    ; boots. The raw native image omits SHT_NOBITS, so clear the complete
    ; linker-defined BSS interval before using the bootstrap stack or tables.
    mov esi, eax
    mov edx, ebx

    ; Establish known flat data segments before the BSS clear. Use CS for the
    ; descriptor-table operand because the incoming DS/ES caches are not part
    ; of the Multiboot2 handoff contract.
    lgdt [cs:gdt64.pointer]
    mov ax, gdt64.data
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    mov edi, __kernel_bss_start
    mov ecx, __kernel_bss_end
    sub ecx, edi
    xor eax, eax
    rep stosb

    ; Native BIOS supplies a poisoned BSS plus two canaries from stage-2.
    ; Verify the complete interval is zero and both adjacent bytes survive.
    ; GRUB does not install these canaries, so it follows the normal path.
    cmp esi, 0x31534F50
    jne .bss_contract_verified
    mov edi, __kernel_bss_start
    mov ecx, __kernel_bss_end
    sub ecx, edi
    xor eax, eax
    repe scasb
    jnz bss_contract_failure
    cmp byte [__kernel_bss_start - 1], 0x5A
    jne bss_contract_failure
    cmp byte [__kernel_bss_end], 0xC3
    jne bss_contract_failure
    mov dx, 0x00E9
    mov al, 'B'
    out dx, al
    mov al, 'S'
    out dx, al
    out dx, al
    mov al, '_'
    out dx, al
    mov al, 'O'
    out dx, al
    mov al, 'K'
    out dx, al
.bss_contract_verified:
    ; DX was used for the debugcon port above; restore the original
    ; handoff pointer from the untouched BIOS/Multiboot EBX register.
    mov edx, ebx
    mov [boot_magic], esi
    mov [boot_info], edx

    ; Temporary bootstrap stack (now known to be zeroed).
    mov esp, stack_top

    ; Build a minimal identity-mapped 64-bit page table:
    ; 0..1 GiB using 2 MiB pages. The full BSS clear above also cleared it.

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

bss_contract_failure:
    mov dx, 0x00E9
    mov al, 'X'
    out dx, al
    cli
.bss_contract_halt:
    hlt
    jmp .bss_contract_halt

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

enter_user_mode:
    ; RDI=entry, RSI=stack_top, RDX=initial capability handle.
    ; Load CPL3-compatible data segments before IRET so the first user
    ; memory access does not inherit the CPL0 data-segment cache.
    mov ax, gdt64.user_data + 3
    mov ds, ax
    mov es, ax
    mov rax, rdi
    mov r8, rdx
    mov rdx, rsi
    push qword 0x23
    push rdx
    pushfq
    ; User-mode timer preemption is not yet scheduler-safe. Keep IF clear
    ; until user interrupt-frame/address-space switching is implemented.
    and qword [rsp], ~0x200
    push qword 0x1B
    push rax
    mov rdi, r8
    iretq

user_mode_exit_trampoline:
    ; This entry is reached only after CPL3 has already transitioned to
    ; CPL0 through INT 0x80 or an exception path. Restore the canonical
    ; kernel CR3/stack before touching kernel-only state.
    mov rsp, stack_top
    call paging_switch_kernel
    call user_mode_test_complete
.user_halt:
    sti
user_mode_exit_idle_wait:
    hlt
user_mode_exit_idle_safe:
    jmp user_mode_exit_idle_wait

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
    ; R15 carries a monotonically advanced test-stage marker for failure reports.
    mov r12, rdi
    mov r15, 1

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

    ; Send a short message through the capability-mediated IPC syscall.
    mov byte [r14 + 1], 'I'
    mov byte [r14 + 2], 'P'
    mov byte [r14 + 3], 'C'
    mov rax, 5
    mov rdi, r12
    lea rsi, [r14 + 1]
    mov rdx, 3
    int 0x80
    test rax, rax
    jnz .user_halt
    mov r15, 3

    ; Receive it back and have the kernel write the message length to user memory.
    mov rax, 6
    mov rdi, r12
    lea rsi, [r14 + 32]
    mov rdx, 64
    lea rcx, [r14 + 16]
    int 0x80
    cmp rax, 3
    jne .user_halt
    cmp dword [r14 + 16], 3
    jne .user_halt
    cmp byte [r14 + 32], 'I'
    jne .user_halt
    cmp byte [r14 + 33], 'P'
    jne .user_halt
    cmp byte [r14 + 34], 'C'
    jne .user_halt
    mov r15, 4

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
    mov r15, 5

    ; Exercise public PROCESS_SPAWN ID 17 from CPL3. The first request has
    ; a bounded blob with a deliberately wrong ABI version; the second pointer
    ; is nonzero but outside the user address space.
    lea rdi, [r14 + 256]
    mov rax, 17                 ; PROSENJIT_SYS_PROCESS_SPAWN
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFEA ; PROSENJIT_SYSCALL_EINVAL
    cmp rax, rbx
    jne .user_halt

    mov rdi, 0xFFFFFFFFFFFFF000
    mov rax, 17
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne .user_halt
    mov r15, 6

    ; The kernel queued a READY direct child and published its PID in our
    ; private test page. Terminate it through CPL3, then reap and verify status.
    mov rdi, [r14 + 128]
    test rdi, rdi
    jz .user_halt
    mov rax, 19                 ; PROSENJIT_SYS_PROCESS_TERMINATE
    mov rsi, 73
    int 0x80
    test rax, rax
    jnz .user_halt

    ; A bad status pointer must fail before the zombie is destructively reaped.
    mov rax, 16                 ; PROSENJIT_SYS_PROCESS_WAIT
    mov rdi, [r14 + 128]
    mov rsi, 0xFFFFFFFFFFFFF000
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne .user_halt

    mov rax, 16                 ; PROSENJIT_SYS_PROCESS_WAIT
    mov rdi, [r14 + 128]
    lea rsi, [r14 + 136]
    int 0x80
    test rax, rax
    jnz .user_halt
    cmp dword [r14 + 136], 73
    jne .user_halt
    mov r15, 7

    ; Create a session-scoped IPC capability, then place it in the v2
    ; spawn request. The kernel transfers a child-local READ|WRITE handle
    ; before publishing the child's initial user frame.
    mov rax, 20                 ; PROSENJIT_SYS_IPC_CREATE
    int 0x80
    test rax, rax
    jz .user_halt
    test rdx, rdx
    jz .user_halt
    cmp rdx, rax
    je .user_halt
    mov [r14 + 200], rax       ; parent->child send endpoint
    mov [r14 + 208], rdx       ; child->parent receive endpoint
    mov [r14 + 1024 + 552], rax
    mov [r14 + 1024 + 560], rdx
    mov r15, 9

    ; Spawn a trusted VFS-backed child through PROCESS_SPAWN ABI v2.
    lea rdi, [r14 + 1024]
    mov rax, 17                 ; PROSENJIT_SYS_PROCESS_SPAWN
    int 0x80
    test rax, rax
    jz .user_halt
    test rdx, rdx               ; successful stage cleanup must be complete
    jnz .user_halt
    mov [r14 + 144], rax
    mov r15, 10

    ; Send a STOP message on this session's private control channel.
    mov dword [r14 + 224], 0x444D4C43
    mov word [r14 + 228], 1
    mov word [r14 + 230], 1
    mov qword [r14 + 232], 0x1234
    mov rax, 5                  ; PROSENJIT_SYS_IPC_SEND
    mov rdi, [r14 + 200]
    lea rsi, [r14 + 224]
    mov rdx, 16
    int 0x80
    test rax, rax
    jnz .user_halt

    ; Poll for ACK. Cooperative yield lets the child consume STOP, reply,
    ; and exit; the scheduler then resumes this parent.
.session_wait_ack:
    mov rax, 21                 ; PROSENJIT_SYS_IPC_TRY_RECEIVE
    mov rdi, [r14 + 208]
    lea rsi, [r14 + 240]
    mov rdx, 16
    lea rcx, [r14 + 256]
    int 0x80
    cmp rax, 16
    je .session_ack_received
    mov rbx, 0xFFFFFFFFFFFFFFF5 ; PROSENJIT_SYSCALL_EAGAIN
    cmp rax, rbx
    jne .user_halt
    mov rax, 22                 ; PROSENJIT_SYS_SCHED_YIELD
    int 0x80
    jmp .session_wait_ack

.session_ack_received:
    cmp dword [r14 + 240], 0x444D4C43
    jne .user_halt
    cmp word [r14 + 244], 1
    jne .user_halt
    cmp word [r14 + 246], 2
    jne .user_halt
    cmp qword [r14 + 248], 0x1234
    jne .user_halt
    cmp dword [r14 + 256], 16
    jne .user_halt
    mov r15, 11

    ; Reap the cooperative child after its ACK and verify its exit status.
.session_wait_exit:
    mov rax, 16                 ; PROSENJIT_SYS_PROCESS_WAIT
    mov rdi, [r14 + 144]
    lea rsi, [r14 + 264]
    int 0x80
    test rax, rax
    jz .session_child_reaped
    mov rbx, 0xFFFFFFFFFFFFFFF5 ; PROSENJIT_SYSCALL_EAGAIN
    cmp rax, rbx
    jne .user_halt
    mov rax, 22                 ; PROSENJIT_SYS_SCHED_YIELD
    int 0x80
    jmp .session_wait_exit

.session_child_reaped:
    cmp dword [r14 + 264], 38
    jne .user_halt
    mov rdi, [r14 + 200]
    mov rax, 3                  ; PROSENJIT_SYS_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rdi, [r14 + 208]
    mov rax, 3                  ; PROSENJIT_SYS_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt
    mov r15, 12

    ; Manual-reset EVENT: initially signaled poll succeeds, RESET makes a
    ; zero-timeout wait fail, SET makes it succeed again, then close the handle.
    mov rax, 23                 ; PROSENJIT_SYS_EVENT_CREATE
    mov edi, 1                  ; manual_reset = true
    mov esi, 1                  ; initially signaled
    int 0x80
    test rax, rax
    jz .user_halt
    mov r13, rax
    mov rax, 26                 ; PROSENJIT_SYS_EVENT_WAIT
    mov rdi, r13
    xor esi, esi                ; zero-timeout poll
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rax, 25                 ; PROSENJIT_SYS_EVENT_RESET
    mov rdi, r13
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rax, 26
    mov rdi, r13
    xor esi, esi
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFF92 ; PROSENJIT_SYSCALL_ETIMEDOUT
    cmp rax, rbx
    jne .user_halt
    mov rax, 24                 ; PROSENJIT_SYS_EVENT_SET
    mov rdi, r13
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rax, 26
    mov rdi, r13
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rdi, r13
    mov rax, 3                  ; PROSENJIT_SYS_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt
    mov r15, 13

    ; Auto-reset EVENT consumes exactly one successful poll; the next poll
    ; must time out. This also checks initial-state and reset-mode ABI fields.
    mov rax, 23                 ; PROSENJIT_SYS_EVENT_CREATE
    xor edi, edi                ; manual_reset = false
    mov esi, 1                  ; initially signaled
    int 0x80
    test rax, rax
    jz .user_halt
    mov r13, rax
    mov rax, 26
    mov rdi, r13
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rax, 26
    mov rdi, r13
    xor esi, esi
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFF92 ; PROSENJIT_SYSCALL_ETIMEDOUT
    cmp rax, rbx
    jne .user_halt
    mov rdi, r13
    mov rax, 3                  ; PROSENJIT_SYS_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt
    mov r15, 14

    ; Ask the kernel to finish the CPL3 test. The kernel validates the
    ; caller privilege and user mapping before returning to its trampoline.
    xor edi, edi
    mov rax, 2
    int 0x80
.user_halt:
    mov rdi, r15
    mov rax, 2                 ; USER_TEST_COMPLETE reports failure stage
    int 0x80
    jmp .user_halt

; A separate finite native process used by the Phase 1 scheduler lifecycle test.
; It validates the initial RDI argument and argc/argv stack, then exits by syscall.
align 16
global user_spawn_lifecycle_test_entry
user_spawn_lifecycle_test_entry:
    test rdi, rdi
    jnz .spawn_session_control_entry
    cmp qword [rsp], 2
    jne .spawn_lifecycle_fail_no_stack
    mov rax, [rsp + 8]
    test rax, rax
    jz .spawn_lifecycle_fail_no_stack
    mov rax, [rsp + 16]
    test rax, rax
    jz .spawn_lifecycle_fail_no_stack

    ; Exercise the inherited VFS root mount and Linux FD syscalls from CPL3.
    ; A missing path must fail without leaking the reserved descriptor slot.
    sub rsp, 16
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel .spawn_missing_fixture_path]
    mov rsi, 1                  ; PROSENJIT_FD_OPEN_READ
    int 0x80
    test rax, rax
    jns .spawn_lifecycle_fail

    ; Open the executable fixture read-only, duplicate its descriptor, and
    ; prove both descriptors share one open-file-description cursor.
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel .spawn_fixture_path]
    mov rsi, 1                  ; PROSENJIT_FD_OPEN_READ
    int 0x80
    test rax, rax
    js .spawn_lifecycle_fail
    test rax, rax
    jnz .spawn_lifecycle_fail   ; failed open must leave fd 0 available
    mov r12, rax                ; original FD

    mov rax, 10                 ; PROSENJIT_SYS_FD_DUP
    mov rdi, r12
    int 0x80
    test rax, rax
    js .spawn_lifecycle_fail
    mov r13, rax                ; duplicated FD

    mov rax, 14                 ; PROSENJIT_SYS_FD_SEEK
    mov rdi, r12
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail

    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r12
    mov rsi, rsp
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne .spawn_lifecycle_fail
    cmp byte [rsp], 0x7F
    jne .spawn_lifecycle_fail
    cmp byte [rsp + 1], 'E'
    jne .spawn_lifecycle_fail
    cmp byte [rsp + 2], 'L'
    jne .spawn_lifecycle_fail
    cmp byte [rsp + 3], 'F'
    jne .spawn_lifecycle_fail

    ; The duplicate must observe offset 4, not offset 0.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r13
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne .spawn_lifecycle_fail
    cmp byte [rsp + 8], 2       ; ELFCLASS64 at shared offset 4
    jne .spawn_lifecycle_fail

    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r13
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail
    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r12
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail
    add rsp, 16
    ; Re-establish the 16-byte scratch area for the writable fixture. The
    ; common failure path below always unwinds exactly one reserved area.
    sub rsp, 16

    ; Open a separate writable fixture and verify the full guest write path.
    ; The backing buffer is bounded in the kernel fixture to 64 bytes.
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel .spawn_write_fixture_path]
    mov rsi, 3                  ; READ | WRITE
    int 0x80
    test rax, rax
    js .spawn_lifecycle_fail
    mov r14, rax

    ; An invalid source range must fail before the provider is called.
    xor esi, esi
    mov rax, 13                 ; PROSENJIT_SYS_FD_WRITE
    mov rdi, r14
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne .spawn_lifecycle_fail

    mov dword [rsp], 0x5A595857 ; "WXYZ"

    ; The first valid-buffer write is rejected by the injected provider error.
    ; The retry must still write at offset zero, proving failure did not move
    ; the shared open-file-description cursor.
    mov rax, 13                 ; PROSENJIT_SYS_FD_WRITE
    mov rdi, r14
    mov rsi, rsp
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFFB ; PROSENJIT_SYSCALL_EIO
    cmp rax, rbx
    jne .spawn_lifecycle_fail

    mov rax, 13                 ; PROSENJIT_SYS_FD_WRITE
    mov rdi, r14
    mov rsi, rsp
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne .spawn_lifecycle_fail

    mov rax, 14                 ; PROSENJIT_SYS_FD_SEEK
    mov rdi, r14
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail

    ; An invalid destination must not consume the shared file cursor.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    xor esi, esi
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne .spawn_lifecycle_fail

    ; The first valid destination read hits the injected provider error.
    ; A retry must still read from offset zero.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFFB ; PROSENJIT_SYSCALL_EIO
    cmp rax, rbx
    jne .spawn_lifecycle_fail

    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne .spawn_lifecycle_fail
    cmp dword [rsp + 8], 0x5A595857
    jne .spawn_lifecycle_fail

    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r14
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail

    mov rax, 8                  ; PROSENJIT_SYS_PROCESS_EXIT
    mov rdi, 37
    int 0x80
.spawn_lifecycle_halt:
    jmp .spawn_lifecycle_halt

.spawn_session_control_entry:
    mov r12, rdi                ; child-local receive capability
    mov r13, rsi                ; child-local send capability
    test r12, r12
    jz .spawn_lifecycle_fail_no_stack
    test r13, r13
    jz .spawn_lifecycle_fail_no_stack
    sub rsp, 32
    mov rax, 6                  ; PROSENJIT_SYS_IPC_RECEIVE (blocking)
    mov rdi, r12
    lea rsi, [rsp]
    mov rdx, 16
    lea rcx, [rsp + 16]
    int 0x80
    cmp rax, 16
    jne .spawn_lifecycle_fail
    cmp dword [rsp], 0x444D4C43
    jne .spawn_lifecycle_fail
    cmp word [rsp + 4], 1
    jne .spawn_lifecycle_fail
    cmp word [rsp + 6], 1
    jne .spawn_lifecycle_fail
    cmp dword [rsp + 16], 16
    jne .spawn_lifecycle_fail
    mov word [rsp + 6], 2       ; STOP -> ACK, preserving the session nonce
    mov rax, 5                  ; PROSENJIT_SYS_IPC_SEND
    mov rdi, r13
    mov rsi, rsp
    mov rdx, 16
    int 0x80
    test rax, rax
    jnz .spawn_lifecycle_fail
    mov rdi, 38
    mov rax, 8                  ; PROSENJIT_SYS_PROCESS_EXIT
    int 0x80
    jmp .spawn_lifecycle_fail

.spawn_lifecycle_fail_no_stack:
    mov rax, 8
    mov rdi, 99
    int 0x80
    jmp .spawn_lifecycle_halt

.spawn_lifecycle_fail:
    add rsp, 16
    mov rax, 8
    mov rdi, 99
    int 0x80
    jmp .spawn_lifecycle_halt

.spawn_missing_fixture_path:
    db "/missing-fd-fixture.elf", 0
.spawn_fixture_path:
    db "/spawn-test.elf", 0
.spawn_write_fixture_path:
    db "/fd-write.bin", 0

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
