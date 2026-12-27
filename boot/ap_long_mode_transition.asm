; 32-bit protected-mode transition stub.
; Executed from the kernel's RX text mapping while paging is still disabled.
; Register contract from the low-memory SIPI trampoline:
;   EBP = SIPI page base
;   EDI = mailbox linear address
;   ESI = observed xAPIC ID
;   EDX = logical CPU ID
;   ESP = AP stack top - 8 (SysV function-entry alignment)
;
; The low SIPI page is RW+NX after paging is enabled. This stub deliberately
; performs CR0.PG and the far jump from kernel .text, preserving W^X.

BITS 32
SECTION .text.ap_transition progbits alloc exec nowrite align=16
GLOBAL pros_ap_long_mode_transition

%define MB_ENTRY_LO 48
%define AP_FAR_POINTER_OFFSET 0x3E8

pros_ap_long_mode_transition:
    ; The mailbox's high entry dword was checked by the real-mode trampoline
    ; and the full C validator. Keep a final nonzero guard before the jump.
    mov eax, [edi + MB_ENTRY_LO]
    test eax, eax
    jz .halt

    ; Build the 16:32 far pointer in the low page as data. Data access remains
    ; valid there after NX is enabled; instruction fetch never returns there.
    mov [ebp + AP_FAR_POINTER_OFFSET], eax
    mov word [ebp + AP_FAR_POINTER_OFFSET + 4], 0x18

    mov eax, cr0
    or eax, 0x80010023
    mov cr0, eax
    jmp far [ebp + AP_FAR_POINTER_OFFSET]

.halt:
    cli
.halt_loop:
    hlt
    jmp .halt_loop

; 64-bit AP entry: install private GDT/TSS/GS/IDT before entering C.
; The temporary IDT is loaded first and has gates targeting selector 0x18
; from the transition GDT. The per-CPU GDT temporarily duplicates kernel
; code at selector 0x18 so the early IDT remains valid across LGDT.
BITS 64
SECTION .text.ap_entry progbits alloc exec nowrite align=16
GLOBAL pros_ap_long_mode_entry
GLOBAL pros_ap_early_fault_halt
EXTERN kernel_ap_early_idtr_temp
EXTERN kernel_ap_early_idtr_kernel
EXTERN kernel_ap_c_entry

%define MB_GDT_BASE       64
%define MB_GDT_LIMIT      72
%define MB_TSS_SELECTOR   74
%define MB_IDT_BASE       80
%define MB_IDT_LIMIT      88
%define MB_CPU_LOCAL_BASE 96

pros_ap_early_fault_halt:
    cli
.early_halt_loop:
    hlt
    jmp .early_halt_loop

pros_ap_long_mode_entry:
    ; The first long-mode instruction installs a 64-bit early IDT.
    lidt [rel kernel_ap_early_idtr_temp]
    cli
    cld
    mov r8, rdi
    mov r9, rsi
    mov r10, rdx
    sub rsp, 24
    mov ax, [r8 + MB_GDT_LIMIT]
    mov [rsp], ax
    mov rax, [r8 + MB_GDT_BASE]
    mov [rsp + 2], rax
    mov r11, [rax + 24]
    mov rdx, 0x00AF9B000000FFFF
    mov [rax + 24], rdx
    lgdt [rsp]
    lidt [rel kernel_ap_early_idtr_kernel]
    mov rax, [r8 + MB_GDT_BASE]
    mov [rax + 24], r11
    push qword 0x08
    lea rax, [rel .gdt_ready]
    push rax
    retfq
.gdt_ready:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    xor eax, eax
    mov fs, ax
    mov gs, ax
    mov ax, [r8 + MB_TSS_SELECTOR]
    ltr ax
    mov rax, [r8 + MB_CPU_LOCAL_BASE]
    mov rdx, rax
    shr rdx, 32
    mov ecx, 0xC0000101
    wrmsr
    xor eax, eax
    xor edx, edx
    mov ecx, 0xC0000102
    wrmsr
    mov ecx, 0xC0000100
    wrmsr
    mov ax, [r8 + MB_IDT_LIMIT]
    mov [rsp], ax
    mov rax, [r8 + MB_IDT_BASE]
    mov [rsp + 2], rax
    lidt [rsp]
    add rsp, 24
    sub rsp, 8
    mov rdi, r8
    mov rsi, r9
    mov rdx, r10
    call kernel_ap_c_entry
    cli
.entry_halt_loop:
    hlt
    jmp .entry_halt_loop
