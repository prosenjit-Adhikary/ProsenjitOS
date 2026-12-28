; ProsenjitOS Multiboot2 header.
; The adapter requires a memory map and accepts optional boot modules,
; then translates both into the loader-neutral ProsenjitOS Boot Protocol v1.

BITS 32

section .multiboot
align 8
mb2_header:
    dd 0xE85250D6              ; Multiboot2 header magic
    dd 0                       ; architecture: i386
    dd mb2_header_end - mb2_header
    dd -(0xE85250D6 + 0 + (mb2_header_end - mb2_header))

    ; Required information request: memory map (tag type 6).
    dw 1                       ; information-request header tag
    dw 0                       ; flags: required
    dd 12                      ; tag header + one requested information type
    dd 6                       ; Multiboot2 memory-map information tag
    align 8, db 0

    ; Optional information request: module tags (tag type 3).
    ; GRUB may omit this tag when no module2 command is configured.
    dw 1                       ; information-request header tag
    dw 1                       ; flags: optional
    dd 12                      ; tag header + one requested information type
    dd 3                       ; Multiboot2 module information tag
    align 8, db 0

    ; Optional framebuffer information request (tag type 8).
    ; GRUB may omit it; the kernel remains usable without graphics.
    dw 1
    dw 1
    dd 12
    dd 8
    align 8, db 0

    ; Optional ACPI RSDP information request (old/new tags 14/15).
    dw 1
    dw 1
    dd 16
    dd 14
    dd 15
    align 8, db 0

    ; End tag
    dw 0
    dw 0
    dd 8
mb2_header_end:

section .note.GNU-stack noalloc noexec nowrite progbits
