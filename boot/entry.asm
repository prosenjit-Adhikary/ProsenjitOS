BITS 32

section .text
global _start
global enter_user_mode
global user_mode_exit_trampoline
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
    ; The CPL3 IRQ path now saves USER frames and switches only to the
    ; bounded wait worker / native spawn reaper allow-list. Keep IF enabled
    ; so finite Windows and native waits can reach their deadline worker.
    pushfq
    push qword 0x1B
    push rax
    mov rdi, r8
    ; Initial CPL3 entry must use the same GS convention as interrupt returns.
    swapgs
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

    ; Establish a known kernel GS sentinel and an empty user GS base.
    ; Per-thread user GS values are published through IA32_KERNEL_GS_BASE.
    xor eax, eax
    xor edx, edx
    mov ecx, 0xC0000101       ; IA32_GS_BASE
    wrmsr
    mov ecx, 0xC0000102       ; IA32_KERNEL_GS_BASE
    wrmsr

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

    ; CPL3 WaitForMultipleObjects must reject duplicate HANDLEs before
    ; touching the underlying auto-reset EVENT state.
    mov eax, 21
    lea rdi, [r14 + 96]
    mov esi, 2
    xor edx, edx
    xor ecx, ecx
    int 0x80
    cmp eax, 0xFFFFFFFF          ; PROSENJIT_WIN_WAIT_FAILED
    jne .user_halt

    ; Invalid single HANDLEs and out-of-range HANDLE arrays fail closed.
    mov eax, 20
    xor edi, edi
    xor esi, esi
    int 0x80
    cmp eax, 0xFFFFFFFF
    jne .user_halt
    mov eax, 21
    mov rdi, 0x00007FFFFFFFFFF8
    mov esi, 2
    xor edx, edx
    xor ecx, ecx
    int 0x80
    cmp eax, 0xFFFFFFFF
    jne .user_halt

    ; PROCESS and THREAD HANDLEs are waitable and remain unsignaled while
    ; the init process and this bootstrap thread are still running.
    mov eax, 20
    mov rdi, [r14 + 32]         ; current PROCESS HANDLE
    xor esi, esi
    int 0x80
    cmp eax, 258                 ; zero-timeout process wait
    jne .user_halt
    mov eax, 20
    mov rdi, [r14 + 40]         ; current THREAD HANDLE
    xor esi, esi
    int 0x80
    cmp eax, 258                 ; zero-timeout thread wait
    jne .user_halt

    ; Mixed WaitAll must reserve then restore an auto-reset EVENT when the
    ; PROCESS member is still unsignaled at the zero-timeout deadline.
    mov eax, 21
    lea rdi, [r14 + 112]        ; [PROCESS, auto-reset EVENT]
    mov esi, 2
    mov edx, 1
    xor ecx, ecx
    int 0x80
    cmp eax, 258
    jne .user_halt

    ; Repeat the mixed WaitAll path with a THREAD member to exercise its owner
    ; queue and prove timeout rollback does not consume the EVENT either.
    mov eax, 21
    lea rdi, [r14 + 128]        ; [THREAD, auto-reset EVENT]
    mov esi, 2
    mov edx, 1
    xor ecx, ecx
    int 0x80
    cmp eax, 258
    jne .user_halt

    ; Terminal PROCESS/THREAD objects remain waitable after registry reap.
    mov eax, 20
    mov rdi, [r14 + 144]        ; retained signaled PROCESS HANDLE
    xor esi, esi
    int 0x80
    test eax, eax
    jne .user_halt
    mov eax, 20
    mov rdi, [r14 + 152]        ; retained signaled THREAD HANDLE
    xor esi, esi
    int 0x80
    test eax, eax
    jne .user_halt

    ; WaitAny reports the terminal PROCESS after an unsignaled EVENT.
    mov eax, 21
    lea rdi, [r14 + 256]        ; [unsignaled EVENT, signaled PROCESS]
    mov esi, 2
    xor edx, edx
    xor ecx, ecx
    int 0x80
    cmp eax, 1                  ; WAIT_OBJECT_0 + index 1
    jne .user_halt

    ; WaitAll succeeds only when both terminal PROCESS and THREAD are signaled.
    mov eax, 21
    lea rdi, [r14 + 240]        ; [signaled PROCESS, signaled THREAD]
    mov esi, 2
    mov edx, 1
    xor ecx, ecx
    int 0x80
    test eax, eax
    jne .user_halt

    ; Finite CPL3 wait must block, expire through the deadline worker,
    ; detach its EVENT/deadline links, and resume via the syscall continuation.
    mov eax, 20
    mov rdi, [r14 + 24]         ; persistent unsignaled manual-reset EVENT
    mov esi, 100                ; 100 ms finite timeout
    int 0x80
    cmp eax, 258                ; WAIT_TIMEOUT after a real blocked continuation
    jne .user_halt

    ; WaitAll [auto-reset signaled, manual-reset unsignaled] must time out
    ; without consuming the auto-reset member.
    mov eax, 21
    lea rdi, [r14 + 80]
    mov esi, 2
    mov edx, 1
    mov ecx, 100                ; finite WaitAll deadline must block too
    int 0x80
    cmp eax, 258                ; WAIT_TIMEOUT after WaitAll continuation
    jne .user_halt

    ; Mixed PROCESS/EVENT WaitAny must publish both owner links, block, and
    ; retire both links when the shared finite deadline wins.
    mov eax, 21
    lea rdi, [r14 + 272]        ; [current PROCESS, unsignaled EVENT]
    mov esi, 2
    xor edx, edx
    mov ecx, 100                ; finite WaitAny deadline
    int 0x80
    cmp eax, 258                ; WAIT_TIMEOUT after mixed-owner continuation
    jne .user_halt

    ; Mixed PROCESS/EVENT WaitAll must retain and drain both owner links.
    mov eax, 21
    lea rdi, [r14 + 288]        ; [current PROCESS, unsignaled EVENT]
    mov esi, 2
    mov edx, 1
    mov ecx, 100                ; finite mixed-owner WaitAll deadline
    int 0x80
    cmp eax, 258                ; WAIT_TIMEOUT after both links detach
    jne .user_halt

    ; The rejected duplicate and incomplete WaitAll must not consume EVENT.
    mov eax, 20
    mov rdi, [r14 + 8]
    xor esi, esi
    int 0x80
    test eax, eax                ; WAIT_OBJECT_0
    jnz .user_halt
    mov eax, 20
    mov rdi, [r14 + 8]
    xor esi, esi
    int 0x80
    cmp eax, 258                  ; WAIT_TIMEOUT after auto-reset consumption
    jne .user_halt

    ; Manual-reset EVENT remains signaled across repeated single waits.
    mov eax, 20
    mov rdi, [r14 + 16]
    xor esi, esi
    int 0x80
    test eax, eax
    jnz .user_halt
    mov eax, 20
    mov rdi, [r14 + 16]
    xor esi, esi
    int 0x80
    test eax, eax
    jnz .user_halt

    ; WaitAny over [unsignaled, signaled] must return index 1.
    mov eax, 21
    lea rdi, [r14 + 64]
    mov esi, 2
    xor edx, edx
    xor ecx, ecx
    int 0x80
    cmp eax, 1                    ; WAIT_OBJECT_0 + winner index
    jne .user_halt

    ; WaitAny leaves the manual-reset EVENT signaled for later waits.
    mov eax, 20
    mov rdi, [r14 + 16]
    xor esi, esi
    int 0x80
    test eax, eax
    jnz .user_halt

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

    ; Receive it back and have the kernel write the message length to user memory.
    mov rax, 6
    mov rdi, r12
    ; Keep IPC receive storage clear of the PROCESS/THREAD HANDLE fixtures.
    lea rsi, [r14 + 160]
    mov rdx, 64
    lea rcx, [r14 + 224]
    int 0x80
    cmp rax, 3
    jne .user_halt
    cmp dword [r14 + 224], 3
    jne .user_halt
    cmp byte [r14 + 160], 'I'
    jne .user_halt
    cmp byte [r14 + 161], 'P'
    jne .user_halt
    cmp byte [r14 + 162], 'C'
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

    ; Release the self THREAD and PROCESS HANDLE references before the
    ; bootstrap thread/process exit path attempts final reaping.
    mov rdi, [r14 + 40]         ; current THREAD HANDLE
    mov eax, 22                 ; PROSENJIT_SYS_WIN_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rdi, [r14 + 32]         ; current PROCESS HANDLE
    mov eax, 22                 ; PROSENJIT_SYS_WIN_HANDLE_CLOSE
    int 0x80
    test rax, rax
    jnz .user_halt

    ; Closing either Windows HANDLE a second time must reject its stale
    ; generation with EBADF, independently of capability HANDLE close.
    mov rdi, [r14 + 40]         ; stale THREAD HANDLE
    mov eax, 22
    int 0x80
    mov r8, 0xFFFFFFFFFFFFFFF6  ; PROSENJIT_SYSCALL_EBADF
    cmp rax, r8
    jne .user_halt
    mov rdi, [r14 + 32]         ; stale PROCESS HANDLE
    mov eax, 22
    int 0x80
    cmp rax, r8
    jne .user_halt

    ; Release retained terminal-object references after their wait checks.
    mov rdi, [r14 + 152]        ; retained terminal THREAD HANDLE
    mov eax, 22
    int 0x80
    test rax, rax
    jnz .user_halt
    mov rdi, [r14 + 144]        ; retained terminal PROCESS HANDLE
    mov eax, 22
    int 0x80
    test rax, rax
    jnz .user_halt

    ; Ask the kernel to finish the CPL3 test. The kernel validates the
    ; caller privilege and user mapping before returning to its trampoline.
    mov rax, 2
    int 0x80
.user_halt:
    jmp .user_halt

; A separate finite native process used by the Phase 1 scheduler lifecycle test.
; It validates the initial RDI argument and argc/argv stack, then exits by syscall.
align 16
global user_spawn_lifecycle_test_entry
user_spawn_lifecycle_test_entry:
    test rdi, rdi
    jnz user_spawn_lifecycle_fail_no_stack
    cmp qword [rsp], 2
    jne user_spawn_lifecycle_fail_no_stack
    mov rax, [rsp + 8]
    test rax, rax
    jz user_spawn_lifecycle_fail_no_stack
    mov rax, [rsp + 16]
    test rax, rax
    jz user_spawn_lifecycle_fail_no_stack

    ; Exercise the inherited VFS root mount and Linux FD syscalls from CPL3.
    ; A missing path must fail without leaking the reserved descriptor slot.
    sub rsp, 16
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel user_spawn_missing_fixture_path]
    mov rsi, 1                  ; PROSENJIT_FD_OPEN_READ
    int 0x80
    test rax, rax
    jns user_spawn_lifecycle_fail

    ; Open the executable fixture read-only, duplicate its descriptor, and
    ; prove both descriptors share one open-file-description cursor.
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel user_spawn_fixture_path]
    mov rsi, 1                  ; PROSENJIT_FD_OPEN_READ
    int 0x80
    test rax, rax
    js user_spawn_lifecycle_fail
    test rax, rax
    jnz user_spawn_lifecycle_fail   ; failed open must leave fd 0 available
    mov r12, rax                ; original FD

    mov rax, 10                 ; PROSENJIT_SYS_FD_DUP
    mov rdi, r12
    int 0x80
    test rax, rax
    js user_spawn_lifecycle_fail
    mov r13, rax                ; duplicated FD

    mov rax, 14                 ; PROSENJIT_SYS_FD_SEEK
    mov rdi, r12
    xor esi, esi
    int 0x80
    test rax, rax
    jnz user_spawn_lifecycle_fail

    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r12
    mov rsi, rsp
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne user_spawn_lifecycle_fail
    cmp byte [rsp], 0x7F
    jne user_spawn_lifecycle_fail
    cmp byte [rsp + 1], 'E'
    jne user_spawn_lifecycle_fail
    cmp byte [rsp + 2], 'L'
    jne user_spawn_lifecycle_fail
    cmp byte [rsp + 3], 'F'
    jne user_spawn_lifecycle_fail

    ; The duplicate must observe offset 4, not offset 0.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r13
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne user_spawn_lifecycle_fail
    cmp byte [rsp + 8], 2       ; ELFCLASS64 at shared offset 4
    jne user_spawn_lifecycle_fail

    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r13
    int 0x80
    test rax, rax
    jnz user_spawn_lifecycle_fail
    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r12
    int 0x80
    test rax, rax
    jnz user_spawn_lifecycle_fail
    add rsp, 16
    ; Re-establish the 16-byte scratch area for the writable fixture. The
    ; common failure path below always unwinds exactly one reserved area.
    sub rsp, 16

    ; Open a separate writable fixture and verify the full guest write path.
    ; The backing buffer is bounded in the kernel fixture to 64 bytes.
    mov rax, 15                 ; PROSENJIT_SYS_FD_OPEN
    lea rdi, [rel user_spawn_write_fixture_path]
    mov rsi, 3                  ; READ | WRITE
    int 0x80
    test rax, rax
    js user_spawn_lifecycle_fail
    mov r14, rax

    ; An invalid source range must fail before the provider is called.
    xor esi, esi
    mov rax, 13                 ; PROSENJIT_SYS_FD_WRITE
    mov rdi, r14
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne user_spawn_lifecycle_fail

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
    jne user_spawn_lifecycle_fail

    mov rax, 13                 ; PROSENJIT_SYS_FD_WRITE
    mov rdi, r14
    mov rsi, rsp
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne user_spawn_lifecycle_fail

    mov rax, 14                 ; PROSENJIT_SYS_FD_SEEK
    mov rdi, r14
    xor esi, esi
    int 0x80
    test rax, rax
    jnz user_spawn_lifecycle_fail

    ; An invalid destination must not consume the shared file cursor.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    xor esi, esi
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFF2 ; PROSENJIT_SYSCALL_EFAULT
    cmp rax, rbx
    jne user_spawn_lifecycle_fail

    ; The first valid destination read hits the injected provider error.
    ; A retry must still read from offset zero.
    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    mov rbx, 0xFFFFFFFFFFFFFFFB ; PROSENJIT_SYSCALL_EIO
    cmp rax, rbx
    jne user_spawn_lifecycle_fail

    mov rax, 12                 ; PROSENJIT_SYS_FD_READ
    mov rdi, r14
    lea rsi, [rsp + 8]
    mov edx, 4
    int 0x80
    cmp rax, 4
    jne user_spawn_lifecycle_fail
    cmp dword [rsp + 8], 0x5A595857
    jne user_spawn_lifecycle_fail

    mov rax, 9                  ; PROSENJIT_SYS_FD_CLOSE
    mov rdi, r14
    int 0x80
    test rax, rax
    jnz user_spawn_lifecycle_fail

    ; Stay in a bounded CPU-only region long enough for several PIT ticks.
    ; The kernel reaper must observe this exact saved CPL3 RIP after a timer
    ; interrupt, not merely after this process exits through the syscall.
global user_spawn_timer_spin_begin
global user_spawn_timer_spin_end
    ; Seed every non-RCX GPR with a distinct 32-bit sentinel. The IRQ0
    ; save/restore path must preserve these values across repeated CPL3 switches.
    mov rax, 0x11111111
    mov rbx, 0x22222222
    mov rdx, 0x33333333
    mov rsi, 0x44444444
    mov rdi, 0x55555555
    mov rbp, 0x66666666
    mov r8,  0x77777777
    mov r9,  0x11111112
    mov r10, 0x22222223
    mov r11, 0x33333334
    mov r12, 0x44444445
    mov r13, 0x55555556
    mov r14, 0x66666667

user_spawn_timer_spin_begin:
    ; Two independent 64-bit counters detect corruption of either RCX or R15.
    mov rcx, 0x04000000
    mov r15, 0x04000000
user_spawn_timer_spin_loop:
    pause
    dec rcx
    dec r15
    jnz user_spawn_timer_spin_loop
user_spawn_timer_spin_end:
    test rcx, rcx
    jnz user_spawn_lifecycle_fail
    test r15, r15
    jnz user_spawn_lifecycle_fail

    ; A mismatch means an interrupted user register was not restored exactly.
    cmp rax, 0x11111111
    jne user_spawn_lifecycle_fail
    cmp rbx, 0x22222222
    jne user_spawn_lifecycle_fail
    cmp rdx, 0x33333333
    jne user_spawn_lifecycle_fail
    cmp rsi, 0x44444444
    jne user_spawn_lifecycle_fail
    cmp rdi, 0x55555555
    jne user_spawn_lifecycle_fail
    cmp rbp, 0x66666666
    jne user_spawn_lifecycle_fail
    cmp r8, 0x77777777
    jne user_spawn_lifecycle_fail
    cmp r9, 0x11111112
    jne user_spawn_lifecycle_fail
    cmp r10, 0x22222223
    jne user_spawn_lifecycle_fail
    cmp r11, 0x33333334
    jne user_spawn_lifecycle_fail
    cmp r12, 0x44444445
    jne user_spawn_lifecycle_fail
    cmp r13, 0x55555556
    jne user_spawn_lifecycle_fail
    cmp r14, 0x66666667
    jne user_spawn_lifecycle_fail

    mov rax, 8                  ; PROSENJIT_SYS_PROCESS_EXIT
    mov rdi, 37
    int 0x80
user_spawn_lifecycle_halt:
    jmp user_spawn_lifecycle_halt

user_spawn_lifecycle_fail_no_stack:
    mov rax, 8
    mov rdi, 99
    int 0x80
    jmp user_spawn_lifecycle_halt

user_spawn_lifecycle_fail:
    add rsp, 16
    mov rax, 8
    mov rdi, 99
    int 0x80
    jmp user_spawn_lifecycle_halt

user_spawn_missing_fixture_path:
    db "/missing-fd-fixture.elf", 0
user_spawn_fixture_path:
    db "/spawn-test.elf", 0
user_spawn_write_fixture_path:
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
    ; kernel_main and filesystem mutation/self-tests can nest large test
    ; frames with 64 KiB scratch buffers. Keep 256 KiB available so compiler
    ; stack probing and nested provider calls cannot underflow into page tables.
    resb 262144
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
