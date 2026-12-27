; ProsenjitOS xAPIC SIPI trampoline, version 1.
; Flat binary embedded in the kernel and copied to a firmware-validated 4 KiB SIPI page.
; The 128-byte mailbox occupies page+0xC00; this image must remain <= 0xC00.
; The BSP executes this artifact only after validated MADT admission and bounded INIT/SIPI setup.
;
; Entry contract: AP starts in real mode with CS:IP = SIPI vector:0000.
; The BSP has already populated and release-published the v1 mailbox.
; Long-mode entry receives:
;   RDI = mailbox linear address
;   RSI = observed xAPIC ID
;   RDX = logical CPU ID
; The non-returning C entry parks the AP after publishing READY or FAILED.

BITS 16
ORG 0

%define MAILBOX_OFF          0x0C00
%define AP_FAR_POINTER_OFFSET 0x3E8
%define AP_TRANSITION_ENTRY_OFFSET 0x3F0
%define MB_MAGIC_LO          0
%define MB_MAGIC_HI          4
%define MB_VERSION           8
%define MB_SIZE              12
%define MB_STATE             16
%define MB_FLAGS             20
%define MB_TARGET_APIC_ID    24
%define MB_LOGICAL_ID        28
%define MB_CR3_LO            40
%define MB_CR3_HI            44
%define MB_ENTRY_LO          48
%define MB_ENTRY_HI          52
%define MB_STACK_LO          56
%define MB_STACK_HI          60
%define MB_GDT_LO            64
%define MB_GDT_HI            68
%define MB_GDT_LIMIT         72
%define MB_TSS_SELECTOR      74
%define MB_IDT_LO            80
%define MB_IDT_HI            84
%define MB_IDT_LIMIT         88
%define MB_CPU_LOCAL_LO      96
%define MB_CPU_LOCAL_HI      100
%define MB_LAPIC_BASE_LO     104
%define MB_LAPIC_BASE_HI     108

%define MAILBOX_MAGIC_LO     0x534F5250
%define MAILBOX_MAGIC_HI     0x00315041
%define MAILBOX_VERSION      1
%define MAILBOX_BYTES        128
%define MAILBOX_PREPARED     1
%define XAPIC_ID_LIMIT       0xFF
%define IDENTITY_BASE        0x00100000
%define IDENTITY_LIMIT       0x40000000

ap_trampoline_start:
    cli
    cld

    ; The SIPI vector supplies the 4 KiB page in CS[15:8].
    mov ax, cs
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x0B00

    movzx ebx, ax
    shl ebx, 4
    mov ebp, ebx ; CPUID clobbers EBX; preserve the SIPI page base.

    ; Install a real-mode IVT immediately. All vectors halt this AP instead
    ; of entering firmware handlers while the BSP owns the machine.
    mov di, 0x0400
    mov ax, ap_halt16
    mov dx, cs
    mov cx, 256
.fill_real_idt:
    mov [di], ax
    mov [di + 2], dx
    add di, 4
    loop .fill_real_idt
    mov word [ap_real_idtr], 1023
    mov eax, ebp
    add eax, 0x0400
    mov [ap_real_idtr + 2], eax
    o32 lidt [ap_real_idtr]

    ; Build a 32-bit exception/NMI IDT in the same low-memory page.
    mov edx, ebp
    add edx, ap_halt16
    mov edi, 0x0800
    mov ecx, 32
.fill_pm32_idt:
    mov eax, edx
    mov [edi], ax
    mov word [edi + 2], 0x08
    mov byte [edi + 4], 0
    mov byte [edi + 5], 0x8E
    shr eax, 16
    mov [edi + 6], ax
    add edi, 8
    loop .fill_pm32_idt
    mov word [ap_pm32_idtr], 255
    mov eax, ebp
    add eax, 0x0800
    mov [ap_pm32_idtr + 2], eax

    ; Validate the small, assembly-consumed part of the handoff before
    ; dereferencing any target addresses.
    cmp dword [MAILBOX_OFF + MB_MAGIC_LO], MAILBOX_MAGIC_LO
    jne near ap_halt16
    cmp dword [MAILBOX_OFF + MB_MAGIC_HI], MAILBOX_MAGIC_HI
    jne near ap_halt16
    cmp dword [MAILBOX_OFF + MB_VERSION], MAILBOX_VERSION
    jne near ap_halt16
    cmp dword [MAILBOX_OFF + MB_SIZE], MAILBOX_BYTES
    jne near ap_halt16
    cmp dword [MAILBOX_OFF + MB_STATE], MAILBOX_PREPARED
    jne near ap_halt16
    cmp dword [MAILBOX_OFF + MB_FLAGS], 0
    jne near ap_halt16

    ; This transition supports only the currently implemented xAPIC backend.
    mov eax, [MAILBOX_OFF + MB_TARGET_APIC_ID]
    cmp eax, XAPIC_ID_LIMIT
    jae near ap_halt16

    ; The current protected-mode bridge loads CR3 through EAX, so the root
    ; must be below 4 GiB. The C validator enforces the same restriction.
    cmp dword [MAILBOX_OFF + MB_CR3_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_CR3_LO]
    test eax, 0xFFF
    jnz near ap_halt16
    test eax, eax
    jz near ap_halt16

    ; All transition addresses must be in the current 1 MiB..1 GiB identity
    ; map. The full per-CPU metadata is checked again by the C entry routine.
    cmp dword [MAILBOX_OFF + MB_ENTRY_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_ENTRY_LO]
    cmp eax, IDENTITY_BASE
    jb near ap_halt16
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt16

    cmp dword [MAILBOX_OFF + MB_STACK_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_STACK_LO]
    cmp eax, IDENTITY_BASE
    jb near ap_halt16
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt16
    test eax, 0x0F
    jnz near ap_halt16

    cmp dword [MAILBOX_OFF + MB_GDT_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_GDT_LO]
    cmp eax, IDENTITY_BASE
    jb near ap_halt16
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt16
    test eax, 7
    jnz near ap_halt16
    cmp word [MAILBOX_OFF + MB_GDT_LIMIT], 55
    jne near ap_halt16
    cmp word [MAILBOX_OFF + MB_TSS_SELECTOR], 0x28
    jne near ap_halt16

    cmp dword [MAILBOX_OFF + MB_IDT_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_IDT_LO]
    cmp eax, IDENTITY_BASE
    jb near ap_halt16
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt16
    test eax, 0xFFF
    jnz near ap_halt16
    cmp word [MAILBOX_OFF + MB_IDT_LIMIT], 4095
    jne near ap_halt16

    cmp dword [MAILBOX_OFF + MB_CPU_LOCAL_HI], 0
    jne near ap_halt16
    mov eax, [MAILBOX_OFF + MB_CPU_LOCAL_LO]
    cmp eax, IDENTITY_BASE
    jb near ap_halt16
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt16
    test eax, 0x3F
    jnz near ap_halt16

    mov eax, [MAILBOX_OFF + MB_LAPIC_BASE_LO]
    test eax, 0xFFF
    jnz near ap_halt16
    mov edx, [MAILBOX_OFF + MB_LAPIC_BASE_HI]
    test edx, 0xFFF00000
    jnz near ap_halt16
    or eax, edx
    jz near ap_halt16

    ; Require APIC, long-mode and NX support before using the corresponding
    ; architectural state. The BSP must have applied the same feature policy.
    mov eax, 0x80000000
    cpuid
    cmp eax, 0x80000001
    jb near ap_halt16
    mov eax, 0x80000001
    cpuid
    and edx, 0x20100000
    cmp edx, 0x20100000
    jne near ap_halt16

    mov eax, 1
    cpuid
    ; APIC and MSR support are both required before touching IA32_APIC_BASE.
    and edx, ((1 << 9) | (1 << 5))
    cmp edx, ((1 << 9) | (1 << 5))
    jne near ap_halt16
    mov ecx, ebx
    shr ecx, 24
    cmp ecx, [MAILBOX_OFF + MB_TARGET_APIC_ID]
    jne near ap_halt16

    ; Install a temporary GDT whose descriptors use flat base-zero segments.
    ; Patch only this private SIPI page; the mailbox remains read-only here.
    mov ebx, ebp
    mov eax, ebx
    add eax, ap_gdt
    mov [ap_gdt_descriptor + 2], eax
    lgdt [ap_gdt_descriptor]

    mov eax, ebx
    add eax, ap_pm32_entry
    mov [ap_far_pointer], eax
    mov word [ap_far_pointer + 4], 0x08

    mov eax, cr0
    or eax, 0x00000001
    mov cr0, eax
    jmp dword far [ap_far_pointer]

ap_halt16:
    cli
.halt:
    hlt
    jmp .halt

BITS 32
ap_pm32_entry:
    ; The real-mode segment cache still addresses this page until SS is reset.
    lidt [ap_pm32_idtr]
    mov esp, ebx
    add esp, 0x0B00
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; EBX still contains the SIPI page's physical base. The temporary stack
    ; was installed before reloading SS so early exceptions remain contained.

    ; Do not inherit/enable FSGSBASE on an AP before the kernel has a
    ; complete FS/GS ABI. Keep this explicit even though an INIT/SIPI AP
    ; starts from reset state; it makes the entry contract self-contained.
    mov eax, cr4
    and eax, 0xFFFEFFFF
    or eax, 0x00000620       ; PAE + OSFXSR + OSXMMEXCPT
    mov cr4, eax

    ; The AP's IA32_APIC_BASE must match the BSP's validated MADT base.
    ; Reject BSP/x2APIC mode and reserved high physical-address bits.
    mov ecx, 0x1B
    rdmsr
    test eax, 0x00000500
    jnz near ap_halt32
    test edx, 0xFFF00000
    jnz near ap_halt32
    mov ecx, eax
    and ecx, 0xFFFFF000
    cmp ecx, [ebp + MAILBOX_OFF + MB_LAPIC_BASE_LO]
    jne near ap_halt32
    mov ecx, edx
    and ecx, 0x000FFFFF
    cmp ecx, [ebp + MAILBOX_OFF + MB_LAPIC_BASE_HI]
    jne near ap_halt32

    ; Enable xAPIC mode only after the AP's physical LAPIC base is validated.
    or eax, 0x00000800
    mov ecx, 0x1B
    wrmsr
    mov ecx, 0x1B
    rdmsr
    test eax, 0x00000800
    jz near ap_halt32
    test eax, 0x00000500
    jnz near ap_halt32
    test edx, 0xFFF00000
    jnz near ap_halt32
    mov ecx, eax
    and ecx, 0xFFFFF000
    cmp ecx, [ebp + MAILBOX_OFF + MB_LAPIC_BASE_LO]
    jne near ap_halt32
    mov ecx, edx
    and ecx, 0x000FFFFF
    cmp ecx, [ebp + MAILBOX_OFF + MB_LAPIC_BASE_HI]
    jne near ap_halt32

    ; Load the validated below-4-GiB page-table root.
    mov eax, [ebx + MAILBOX_OFF + MB_CR3_LO]
    mov cr3, eax

    ; Enable syscall, long mode and NX before paging is enabled.
    mov ecx, 0xC0000080
    rdmsr
    or eax, 0x00000901
    wrmsr

    ; Prepare the SysV C-entry arguments while paging is still disabled.
    ; The SIPI page becomes NX after PG is set, so hand off to a 32-bit
    ; transition stub in kernel RX text before enabling paging.
    mov ebp, ebx
    lea edi, [ebp + MAILBOX_OFF]
    mov eax, 1
    cpuid
    mov esi, ebx
    shr esi, 24
    and esi, 0xFF
    cmp esi, [edi + MB_TARGET_APIC_ID]
    jne near ap_halt32

    mov edx, [edi + MB_LOGICAL_ID]
    mov esp, [edi + MB_STACK_LO]
    test esp, esp
    jz near ap_halt32
    test esp, 0x0F
    jnz near ap_halt32
    sub esp, 8
    mov dword [esp], 0
    mov dword [esp + 4], 0

    ; The BSP patches this RX kernel transition-stub address after copying
    ; the image. It must be in the current identity-mapped kernel range.
    mov eax, [ebp + AP_TRANSITION_ENTRY_OFFSET]
    cmp eax, IDENTITY_BASE
    jb near ap_halt32
    cmp eax, IDENTITY_LIMIT
    jae near ap_halt32
    jmp eax

ap_halt32:
    cli
.halt:
    hlt
    jmp .halt

align 8
ap_gdt:
    dq 0x0000000000000000
    dq 0x00CF9A000000FFFF ; 0x08: 32-bit code
    dq 0x00CF92000000FFFF ; 0x10: data
    dq 0x00AF9A000000FFFF ; 0x18: 64-bit code
    dq 0x00CF92000000FFFF ; 0x20: data
ap_gdt_end:

ap_gdt_descriptor:
    dw ap_gdt_end - ap_gdt - 1
    dd 0

%if ($-$$) > AP_FAR_POINTER_OFFSET
    %error "AP trampoline code overlaps the fixed far-pointer slot"
%endif
times AP_FAR_POINTER_OFFSET - ($-$$) db 0
ap_far_pointer:
    dd 0
    dw 0

times AP_TRANSITION_ENTRY_OFFSET - ($-$$) db 0
ap_transition_entry:
    dd 0

ap_real_idtr:
    dw 1023
    dd 0

ap_pm32_idtr:
    dw 255
    dd 0

ap_trampoline_end:
