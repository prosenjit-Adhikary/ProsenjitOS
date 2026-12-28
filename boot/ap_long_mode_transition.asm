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
