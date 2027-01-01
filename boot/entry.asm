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
    ; Check the standard maximum leaf before consuming CPUID.01H.
    mov eax, 0
    xor ecx, ecx
    cpuid
    cmp eax, 1
    jb .no_leaf1
    mov eax, 1
    xor ecx, ecx
    cpuid
    mov [boot_leaf1_edx], edx
    jmp .leaf1_captured
.no_leaf1:
    mov dword [boot_leaf1_edx], 0
.leaf1_captured:
    mov edx, [boot_leaf1_edx]

    ; MSR support is required by the x86-64 syscall/segment ABI. Start with
    ; deterministic zero FS/GS bases before loading the IDT; firmware may have
    ; left stale IA32_GS_BASE or IA32_KERNEL_GS_BASE values behind.
    test edx, (1 << 5)
    jz security_halt
    xor eax, eax
    xor edx, edx
    mov ecx, 0xC0000100          ; IA32_FS_BASE
    wrmsr
    mov ecx, 0xC0000101          ; IA32_GS_BASE
    wrmsr
    mov ecx, 0xC0000102          ; IA32_KERNEL_GS_BASE
    wrmsr

    ; Never permit userspace FSGSBASE instructions to bypass validated
    ; per-thread FS/GS state. Recheck and clear CR4.FSGSBASE early.
    mov rax, cr4
    and rax, ~(1 << 16)
    mov cr4, rax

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
    cli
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
    ; The kernel publishes two validated process-owned CPL3 frames before
    ; this entry. Enable maskable interrupts only after IRETQ enters CPL3.
    or qword [rsp], 0x200
    push qword 0x1B
    push rax
    mov rdi, r8
    ; Kernel GS is held in KERNEL_GS_BASE while CPL3 runs.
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
    cli
    hlt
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
    mov rbx, 0xFFFFFFFFFFFFFFF7
    cmp rax, rbx
    jne .user_halt

.skip_rootfs_file_syscalls:
    ; AP user workers can publish the shared marker before this BSP
    ; thread resumes. Require both worker startup and two real scheduler-
    ; counted CPL3->CPL3 handoffs before completing the user-mode test.
    mov r15d, 0x10000000
.wait_for_user_preemption:
    cmp byte [r14 + 8], 0xA5
    jne .retry_user_preemption
    cmp qword [r14 + 24], 2
    jae .complete_user_preemption
.retry_user_preemption:
    pause
    dec r15d
    jnz .wait_for_user_preemption
    ; A bounded timeout still enters the kernel's completion gate, which
    ; emits the observed scheduler/probe counts and fails closed.
.complete_user_preemption:
    ; The four-vCPU runtime fixture publishes a second, dedicated IPC
    ; capability only after three AP workers have been admitted. A zero
    ; handle means this is a single-/partial-CPU boot and this SMP-only
    ; scenario is intentionally not entered.
    mov r13, [r14 + 40]
    test r13, r13
    jz .skip_smp_ipc_test

    ; Block on a separate channel. The kernel publishes +48 only after this
    ; thread is registered as a waiter; the AP sender then wakes this receiver.
    mov rax, 6
    mov rdi, r13
    lea rsi, [r14 + 80]
    mov rdx, 64
    lea rcx, [r14 + 88]
    int 0x80
    cmp rax, 3
    jne .user_halt
    cmp dword [r14 + 88], 3
    jne .user_halt
    cmp byte [r14 + 80], 'S'
    jne .user_halt
    cmp byte [r14 + 81], 'M'
    jne .user_halt
    cmp byte [r14 + 82], 'P'
    jne .user_halt
    cmp byte [r14 + 48], 0xA5
    jne .user_halt
    mov rax, [r14 + 56]
    cmp rax, 4
    jae .user_halt
    mov rcx, [r14 + 64]
    cmp rcx, 4
    jae .user_halt
    cmp rax, rcx
    je .user_halt

    ; Release the dedicated capability after the resumed receive has consumed
    ; its message; the channel's object reference remains protected by kernel
    ; ownership until the boot test exits.
    mov rdi, r13
    mov rax, 3
    int 0x80
    test rax, rax
    jnz .user_halt

.skip_smp_ipc_test:
    ; Persistent native-root fixture: exercise the filesystem ABI from
    ; CPL3 only when TEST_BOOT seeded the process-owned file on ProsenjitFS.
    cmp byte [r14 + 112], 1
    jne .finish_user_test

    mov byte [r14 + 120], 1 ; stage 1: chdir
    ; CHDIR to the process root, then open the seeded file by relative path.
    mov rax, 9
    lea rdi, [r14 + 192]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; A regular file cannot become the process cwd.
    mov byte [r14 + 120], 2 ; stage 2: reject non-directory cwd
    mov rax, 9
    lea rdi, [r14 + 128]
    int 0x80
    cmp rax, -20                 ; PROSENJIT_SYSCALL_ENOTDIR
    jne .rootfs_syscall_fail

    ; A missing path preserves ENOENT instead of collapsing to EPERM.
    mov rax, 9
    lea rdi, [r14 + 384]
    int 0x80
    cmp rax, -2                  ; PROSENJIT_SYSCALL_ENOENT
    jne .rootfs_syscall_fail

    ; A directory without execute/search permission cannot become cwd.
    mov rax, 9
    lea rdi, [r14 + 416]
    int 0x80
    cmp rax, -13                 ; PROSENJIT_SYSCALL_EPERM
    jne .rootfs_syscall_fail

    mov byte [r14 + 120], 3 ; stage 3: open/read seeded file
    mov rax, 10
    lea rdi, [r14 + 128]
    mov rsi, 1                  ; PROSENJIT_OPEN_READ
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax

    ; Read the exact seeded bytes and compare the contents.
    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 320]
    mov rdx, 6
    int 0x80
    cmp rax, 6
    jne .rootfs_syscall_fail
    cmp dword [r14 + 320], 0x746F6F72 ; "root"
    jne .rootfs_syscall_fail
    cmp word [r14 + 324], 0x7366     ; "fs"
    jne .rootfs_syscall_fail

    mov byte [r14 + 120], 3 ; stage 3: enforce read-only handle rights
    ; A read-only handle must not grant write authority.
    mov rax, 12
    mov rdi, r15
    lea rsi, [r14 + 176]
    mov rdx, 3
    int 0x80
    cmp rax, -9                  ; Capability mismatch is reported as EBADF.
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 4 ; stage 4: append
    ; Append "-io" through an append-only write-capable open.
    mov rax, 10
    lea rdi, [r14 + 128]
    mov rsi, 18                 ; WRITE | APPEND
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 12
    mov rdi, r15
    lea rsi, [r14 + 176]
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 5 ; stage 5: verify append contents
    ; Reopen and verify the full nine-byte result, including append ordering.
    mov rax, 10
    lea rdi, [r14 + 128]
    mov rsi, 1                  ; READ
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 336]
    mov rdx, 9
    int 0x80
    cmp rax, 9
    jne .rootfs_syscall_fail
    cmp dword [r14 + 336], 0x746F6F72 ; "root"
    jne .rootfs_syscall_fail
    cmp dword [r14 + 340], 0x692D7366 ; "fs-i"
    jne .rootfs_syscall_fail
    cmp byte [r14 + 344], 'o'
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 6 ; stage 6: create/write file
    ; Create a new process-root-relative file, write it, and read it back.
    mov rax, 10
    lea rdi, [r14 + 224]
    mov rsi, 10                 ; WRITE | CREATE
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 12
    mov rdi, r15
    lea rsi, [r14 + 256]
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 7 ; stage 7: verify created file
    mov rax, 10
    lea rdi, [r14 + 224]
    mov rsi, 1                  ; READ
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 352]
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    cmp dword [r14 + 352], 0x0077656E ; "new"
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 8 ; stage 8: enumerate root directory
    ; Enumerate the process root. A failed user copy must not consume a dirent.
    mov rax, 13
    lea rdi, [r14 + 300]
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 14
    mov rdi, r15
    xor rsi, rsi
    int 0x80
    cmp rax, -14               ; NULL dirent pointer -> EFAULT
    jne .rootfs_syscall_fail
    mov rax, 14
    mov rdi, r15
    lea rsi, [r14 + 512]
    int 0x80
    cmp rax, 1
    jne .rootfs_syscall_fail
    mov eax, [r14 + 512 + 256]
    cmp eax, 1
    je .rootfs_dirent_type_valid
    cmp eax, 2
    jne .rootfs_syscall_fail
.rootfs_dirent_type_valid:
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 9 ; stage 9: invalid flags/pointers
    ; Invalid open flags and NULL user pointers fail with ABI errno values.
    mov rax, 10
    lea rdi, [r14 + 128]
    xor esi, esi
    int 0x80
    cmp rax, -22
    jne .rootfs_syscall_fail
    mov rax, 10
    xor edi, edi
    mov esi, 1
    int 0x80
    cmp rax, -14
    jne .rootfs_syscall_fail


    ; Exercise mkdir/unlink/rmdir using a separate process-rooted directory.
    mov byte [r14 + 120], 10 ; stage 10: namespace create and type checks
    mov rax, 17
    lea rdi, [r14 + 1024]        ; rootfs-syscall-dir
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 17
    lea rdi, [r14 + 1024]
    int 0x80
    cmp rax, -17                 ; EEXIST
    jne .rootfs_syscall_fail
    mov rax, 18
    lea rdi, [r14 + 1024]
    int 0x80
    cmp rax, -21                 ; EISDIR
    jne .rootfs_syscall_fail

    ; Prepare a separate parent for cross-directory regular-file rename.
    mov rax, 17
    lea rdi, [r14 + 1536]       ; /rootfs-syscall-moved-dir
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; Exercise directory-cycle prevention on a separate tree that does not
    ; contain cwd, so EINVAL proves the descendant check rather than EBUSY.
    mov rax, 17
    lea rdi, [r14 + 1408]       ; /rootfs-syscall-cycle
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 17
    lea rdi, [r14 + 1440]       ; /rootfs-syscall-cycle/child
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; Cross-parent directory moves are deliberately rejected until VFS can
    ; update every live vnode-parent alias without weakening process-root checks.
    mov rax, 21
    lea rdi, [r14 + 1408]       ; source directory
    lea rsi, [r14 + 1088]       ; destination under /rootfs-syscall-dir
    int 0x80
    cmp rax, -95                ; ENOTSUP: stale cwd ancestry must not be possible
    jne .rootfs_syscall_fail

    mov rax, 21
    lea rdi, [r14 + 1408]       ; source directory
    lea rsi, [r14 + 1472]       ; destination beneath source
    int 0x80
    cmp rax, -22                ; EINVAL: refuse directory cycle
    jne .rootfs_syscall_fail
    mov rax, 19
    lea rdi, [r14 + 1440]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 19
    lea rdi, [r14 + 1408]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; Create a nested file from the process root and verify non-empty rmdir.
    mov rax, 10
    lea rdi, [r14 + 1088]        ; rootfs-syscall-dir/child.txt
    mov rsi, 10                  ; WRITE | CREATE
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 12
    mov rdi, r15
    lea rsi, [r14 + 256]         ; "new"
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; Move the regular file to a different parent, check fresh STAT metadata,
    ; reopen/read its bytes, then move it back before continuing cwd tests.
    mov byte [r14 + 120], 21 ; stage 21: cross-parent file rename
    mov rax, 21
    lea rdi, [r14 + 1088]       ; rootfs-syscall-dir/child.txt
    lea rsi, [r14 + 1568]       ; /rootfs-syscall-moved-dir/child.txt
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 22 ; stage 22: STAT after cross-parent move
    mov rax, 20
    lea rdi, [r14 + 1568]
    lea rsi, [r14 + 1280]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    cmp qword [r14 + 1280], 3
    jne .rootfs_syscall_fail
    cmp word [r14 + 1298], 1
    jne .rootfs_syscall_fail

    mov byte [r14 + 120], 23 ; stage 23: read after cross-parent move
    mov rax, 10
    lea rdi, [r14 + 1568]
    mov rsi, 1
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 1200]
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    cmp dword [r14 + 1200], 0x0077656E ; "new"
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov byte [r14 + 120], 24 ; stage 24: restore original parent
    mov rax, 21
    lea rdi, [r14 + 1568]
    lea rsi, [r14 + 1088]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 25 ; stage 25: remove temporary parent
    mov rax, 19
    lea rdi, [r14 + 1536]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov rax, 19
    lea rdi, [r14 + 1024]
    int 0x80
    cmp rax, -39                 ; ENOTEMPTY
    jne .rootfs_syscall_fail

    ; Switch cwd into the new directory; all subsequent child paths are relative.
    mov byte [r14 + 120], 11 ; stage 11: entering cwd
    mov rax, 9
    lea rdi, [r14 + 1024]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 12 ; stage 12: cwd entered

    ; The current directory (and its ancestor) cannot be removed while it is cwd.
    mov rax, 19
    lea rdi, [r14 + 1056]        ; /rootfs-syscall-dir
    int 0x80
    cmp rax, -16                 ; EBUSY
    jne .rootfs_syscall_fail
    mov byte [r14 + 120], 13 ; stage 13: cwd ancestor protected

    mov rax, 10
    lea rdi, [r14 + 1120]        ; child.txt relative to cwd
    mov rsi, 3                   ; READ | WRITE
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov byte [r14 + 120], 14 ; stage 14: relative file open

    mov rax, 15                  ; FILE_SEEK(handle, absolute offset)
    mov rdi, r15
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 15 ; stage 15: initial seek

    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 1200]
    mov rdx, 3
    int 0x80
    cmp rax, 3
    jne .rootfs_syscall_fail
    cmp dword [r14 + 1200], 0x0077656E ; "new"
    jne .rootfs_syscall_fail
    mov byte [r14 + 120], 16 ; stage 16: original data read

    mov rax, 16                  ; FILE_TRUNCATE(handle, size=2)
    mov rdi, r15
    mov esi, 2
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 17 ; stage 17: truncate

    mov rax, 15
    mov rdi, r15
    xor esi, esi
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 18 ; stage 18: seek after truncate

    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 1200]
    mov rdx, 3
    int 0x80
    cmp rax, 2
    jne .rootfs_syscall_fail
    cmp word [r14 + 1200], 0x656E ; "ne"
    jne .rootfs_syscall_fail
    mov byte [r14 + 120], 19 ; stage 19: verify truncated content

    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov byte [r14 + 120], 20 ; stage 20: file handle closed

    ; RENAME is confined to the process root and serialized with namespace
    ; mutations. Rename the just-truncated file relative to cwd.
    mov byte [r14 + 120], 26 ; stage 26: process-rooted STAT and RENAME
    mov rax, 21
    lea rdi, [r14 + 1120]        ; child.txt
    lea rsi, [r14 + 1152]        ; child-renamed.txt
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    ; STAT returns a fixed-width snapshot; verify exact size and file type.
    mov rax, 20
    lea rdi, [r14 + 1152]
    lea rsi, [r14 + 1280]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    cmp qword [r14 + 1280], 2
    jne .rootfs_syscall_fail
    cmp word [r14 + 1298], 1    ; PROSENJIT_STAT_FILE
    jne .rootfs_syscall_fail

    ; STAT of the process root must report a directory; a missing path and
    ; an invalid output pointer must fail without changing namespace state.
    mov rax, 20
    lea rdi, [r14 + 192]        ; "/"
    lea rsi, [r14 + 1320]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    cmp word [r14 + 1338], 2    ; PROSENJIT_STAT_DIRECTORY
    jne .rootfs_syscall_fail
    mov rax, 20
    lea rdi, [r14 + 384]        ; missing path
    lea rsi, [r14 + 1320]
    int 0x80
    cmp rax, -2                 ; ENOENT
    jne .rootfs_syscall_fail
    mov rax, 20
    lea rdi, [r14 + 1152]
    xor esi, esi
    int 0x80
    cmp rax, -14                ; EFAULT
    jne .rootfs_syscall_fail

    ; The source directory cannot be moved while it contains cwd.
    mov rax, 21
    lea rdi, [r14 + 1056]       ; /rootfs-syscall-dir
    lea rsi, [r14 + 1536]       ; /rootfs-syscall-moved-dir
    int 0x80
    cmp rax, -16                ; EBUSY
    jne .rootfs_syscall_fail

    ; A missing source must not be treated as a successful no-op.
    mov rax, 21
    lea rdi, [r14 + 384]
    lea rsi, [r14 + 1152]
    int 0x80
    cmp rax, -2                 ; ENOENT
    jne .rootfs_syscall_fail

    ; Reopen the renamed file and confirm the persisted contents are intact.
    mov rax, 10
    lea rdi, [r14 + 1152]
    mov rsi, 1                  ; READ
    int 0x80
    mov rcx, rax
    shr rcx, 32
    test ecx, ecx
    jnz .rootfs_syscall_fail
    mov r15, rax
    mov rax, 11
    mov rdi, r15
    lea rsi, [r14 + 1200]
    mov rdx, 2
    int 0x80
    cmp rax, 2
    jne .rootfs_syscall_fail
    cmp word [r14 + 1200], 0x656E ; "ne"
    jne .rootfs_syscall_fail
    mov rax, 3
    mov rdi, r15
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail

    mov rax, 18                  ; UNLINK renamed file relative to cwd
    lea rdi, [r14 + 1152]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 19                  ; still cannot remove current cwd
    lea rdi, [r14 + 1056]
    int 0x80
    cmp rax, -16                 ; EBUSY
    jne .rootfs_syscall_fail

    mov rax, 9                   ; return to process root
    lea rdi, [r14 + 192]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 19                  ; RMDIR rootfs-syscall-dir
    lea rdi, [r14 + 1024]
    int 0x80
    test rax, rax
    jnz .rootfs_syscall_fail
    mov rax, 19
    lea rdi, [r14 + 1024]
    int 0x80
    cmp rax, -2                  ; ENOENT after successful removal
    jne .rootfs_syscall_fail

    mov byte [r14 + 120], 0xA5 ; all persistent-root syscall checks passed
.rootfs_syscall_fail:
    ; Preserve the exact failing CPL3 syscall result for kernel serial diagnostics.
    mov [r14 + 4000], rax
    jmp .finish_user_test

.finish_user_test:
    mov rax, 2
    int 0x80
.user_halt:
    jmp .user_halt

; A distinct user entry point used by the second process-owned thread. It
; shares the process data page but has a separately mapped user stack.
align 16
global user_preempt_worker_entry
user_preempt_worker_entry:
    ; Touch this worker's private CPL3 stack page before publishing progress.
    ; Each AP worker has a distinct RSP/top mapping; a missing or read-only
    ; user stack faults here instead of passing only a page-table inspection.
    push rax
    mov rax, 0x0000008000001008
    mov byte [rax], 0xA5
    pop rax
.user_preempt_worker_spin:
    pause
    jmp .user_preempt_worker_spin

; Dedicated AP-side sender for the cross-CPU blocked-receiver acceptance test.
; RDI is the separately granted write/read capability for the test channel.
align 16
global user_smp_ipc_sender_entry
user_smp_ipc_sender_entry:
    mov r12, rdi
    push rax
    mov rax, 0x0000008000001008
    mov byte [rax], 0xA5
    pop rax
    mov r13, 0x0000008000001000
    mov byte [r13 + 8], 0xA5
.wait_for_smp_ipc_receiver:
    cmp byte [r13 + 48], 0xA5
    jne .wait_for_smp_ipc_receiver
    mov byte [r13 + 96], 'S'
    mov byte [r13 + 97], 'M'
    mov byte [r13 + 98], 'P'
.smp_ipc_send_retry:
    mov rax, 5
    mov rdi, r12
    lea rsi, [r13 + 96]
    mov rdx, 3
    int 0x80
    test rax, rax
    jnz .smp_ipc_send_retry
.smp_ipc_sender_spin:
    pause
    jmp .smp_ipc_sender_spin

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
