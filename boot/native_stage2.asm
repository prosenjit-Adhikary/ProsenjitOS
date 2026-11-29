BITS 16
ORG 0x8000

%macro DEBUG_CHAR 1
    push ax
    push dx
    mov dx, 0x00E9
    mov al, %1
    out dx, al
    pop dx
    pop ax
%endmacro

%ifndef KERNEL_LBA
%define KERNEL_LBA 15
%endif
%ifndef KERNEL_SECTORS
%define KERNEL_SECTORS 1
%endif
%ifndef KERNEL_MEMORY_END
%error "KERNEL_MEMORY_END must be supplied from the linked ELF __kernel_end symbol"
%endif

%define E820_BUFFER 0x5000
%define EDD_BUFFER  0x5400
%define BOOT_V1_BUFFER 0x6000
%define BOOT_V1_SIZE   1000
%define BOOT_V1_END    (BOOT_V1_BUFFER + BOOT_V1_SIZE)
%define BOOT_V1_MAGIC  0x31534F50
; BIOS reads use a bounded 32 KiB bounce buffer. Each chunk is copied to
; the 1 MiB kernel destination in protected mode before the next BIOS read.
; E820 validation covers the entire bounce buffer and the complete destination.
%define LOAD_BUFFER 0x10000
%define LOAD_LIMIT  0x18000
%define LOAD_CHUNK_SECTORS 64
%define KERNEL_LOAD 0x100000
%define STAGE2_MAX_SECTORS 24

start:
    DEBUG_CHAR 'A'
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [boot_drive], dl

    ; Validate the ACPI 6.6 E820 extended-attribute policy before querying
    ; firmware: malformed reserved bits fail closed, and error-log memory
    ; must never be classified as allocator-usable RAM.
    call e820_attribute_selftest
    jc fatal
    call e820_record_validation_selftest
    jc fatal
    call e820_terminal_carry_selftest
    jc fatal

    ; Gather the firmware E820 memory map before entering protected mode.
    call collect_e820
    jc fatal
    DEBUG_CHAR 'B'
    call validate_load_ranges
    jc fatal

    ; Ask EDD 3.0 for a verifiable ISA/ATA or PCI/ATA device path. Failure
    ; is non-fatal for boot; the kernel will refuse direct ATA storage access.
    call collect_edd_ata_path

    ; Build a bounded v1 handoff and retain the validated EDD/ATA path.
    call build_boot_v1_info
    jc fatal

    ; Enable A20 before protected-mode copies write above the 1 MiB boundary.
    ; Fast A20 (port 0x92) is supported by the QEMU/PC BIOS targets used here.
    in al, 0x92
    or al, 0x02
    and al, 0xFE
    out 0x92, al

    ; Load the flat kernel image from the native disk layout.
    DEBUG_CHAR 'C'
    call load_kernel
    jc fatal
    DEBUG_CHAR 'F'

    ; Enter 32-bit protected mode. The kernel's own entry point will then
    ; build its final x86-64 page tables and enter long mode.
    cli
    lgdt [gdt32.pointer]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp gdt32.code:protected_entry

; Input: EAX=E820 type, EDX=complete 24-byte attributes or normalized 1
; for a 20..23-byte response. Output: EAX=1 usable, EAX=2 reserved.
; Carry reports malformed attributes. ACPI 6.6 Table 15.5 requires bit 0
; set, bits 2:1 and 31:4 clear; bit 3 marks an error-log range (reserved).
e820_classify_record:
    test edx, 1
    jz .invalid
    test edx, 0xFFFFFFF6
    jnz .invalid
    cmp eax, 1
    jne .reserved
    test edx, 8
    jnz .reserved
    mov eax, 1
    clc
    ret
.reserved:
    mov eax, 2
    clc
    ret
.invalid:
    stc
    ret

; Input: ECX=BIOS-returned descriptor length, DI=descriptor buffer.
; Accept the required 20-byte prefix through the supplied 24-byte maximum.
; Partial extension bytes (20..23) are ignored and reset to the legacy value.
; Carry reports a malformed size or invalid complete 24-byte attributes.
e820_validate_record:
    cmp ecx, 20
    jb .invalid
    cmp ecx, 24
    ja .invalid
    cmp ecx, 24
    je .attributes
    mov dword [di + 20], 1
.attributes:
    mov eax, [di + 16]
    mov edx, [di + 20]
    call e820_classify_record
    ret
.invalid:
    stc
    ret

; A carry-set follow-up call is a valid terminal indication only after
; at least one complete descriptor has already been accepted in this pass.
e820_carry_is_terminal:
    test bp, bp
    jz .invalid
    clc
    ret
.invalid:
    stc
    ret

; Exercise usable, reserved, error-log, and malformed attribute combinations.
e820_attribute_selftest:
    mov eax, 1
    mov edx, 1
    call e820_classify_record
    jc .fail
    cmp eax, 1
    jne .fail

    mov eax, 1
    mov edx, 9
    call e820_classify_record
    jc .fail
    cmp eax, 2
    jne .fail

    mov eax, 6
    mov edx, 1
    call e820_classify_record
    jc .fail
    cmp eax, 2
    jne .fail

    mov eax, 1
    xor edx, edx
    call e820_classify_record
    jnc .fail

    mov eax, 1
    mov edx, 3
    call e820_classify_record
    jnc .fail

    mov eax, 1
    mov edx, 5
    call e820_classify_record
    jnc .fail

    mov eax, 1
    mov edx, 0x80000001
    call e820_classify_record
    jnc .fail
    clc
    ret
.fail:
    stc
    ret

; Exercise ECX boundaries and ensure partial extension bytes never leak into
; the ACPI attribute classifier.
e820_record_validation_selftest:
    mov di, E820_BUFFER + 4
    mov dword [di + 16], 1
    mov dword [di + 20], 0xFFFFFFF6
    mov ecx, 20
    call e820_validate_record
    jc .fail
    cmp eax, 1
    jne .fail
    cmp dword [di + 20], 1
    jne .fail

    mov dword [di + 20], 0xFFFFFFF6
    mov ecx, 21
    call e820_validate_record
    jc .fail
    cmp eax, 1
    jne .fail
    cmp dword [di + 20], 1
    jne .fail

    mov dword [di + 20], 0xFFFFFFF6
    mov ecx, 22
    call e820_validate_record
    jc .fail
    cmp eax, 1
    jne .fail
    cmp dword [di + 20], 1
    jne .fail

    mov dword [di + 20], 0xFFFFFFF6
    mov ecx, 23
    call e820_validate_record
    jc .fail
    cmp eax, 1
    jne .fail
    cmp dword [di + 20], 1
    jne .fail

    mov dword [di + 20], 1
    mov ecx, 24
    call e820_validate_record
    jc .fail
    cmp eax, 1
    jne .fail

    mov ecx, 19
    call e820_validate_record
    jnc .fail
    mov ecx, 25
    call e820_validate_record
    jnc .fail

    mov dword [di + 20], 9
    mov ecx, 24
    call e820_validate_record
    jc .fail
    cmp eax, 2
    jne .fail

    mov dword [di + 20], 3
    mov ecx, 24
    call e820_validate_record
    jnc .fail
    clc
    ret
.fail:
    stc
    ret

; Verify that first-call CF is an error and later CF after a valid record is
; accepted as the ACPI-documented terminal-call completion form.
e820_terminal_carry_selftest:
    push bp
    xor bp, bp
    call e820_carry_is_terminal
    jnc .fail
    mov bp, 1
    call e820_carry_is_terminal
    jc .fail
    pop bp
    clc
    ret
.fail:
    pop bp
    stc
    ret

collect_e820:
    xor ebx, ebx
    mov di, E820_BUFFER + 4
    xor bp, bp
.next:
    ; E820 BIOSes may return 20..24 bytes. Only a complete 24-byte response
    ; carries extended attributes; partial extension bytes are reset to the
    ; ACPI 6.6 legacy value (bit 0 set, all other reserved bits clear).
    mov dword [di + 20], 1
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    push bp
    int 0x15
    pop bp
    ; ACPI permits CF on a follow-up call to indicate that the last descriptor
    ; was already returned. Ignore every output register/buffer byte on CF.
    jc .carry_done
    cmp eax, 0x534D4150
    jne .fail
    call e820_validate_record
    jc .fail
    inc bp
    add di, 24
    ; The fixed E820 buffer holds at most 32 records. Never silently
    ; truncate a longer firmware map: doing so could omit reserved ranges
    ; and make the kernel treat incomplete memory information as complete.
    test ebx, ebx
    jz .done
    cmp bp, 32
    jae .fail
    jmp .next
.done:
    mov [E820_BUFFER], bp
    cmp bp, 0
    je .fail
    clc
    ret
.carry_done:
    ; A CF-set first request is an error; only a prior valid map permits
    ; the documented terminal-call completion form.
    call e820_carry_is_terminal
    jc .fail
    jmp .done
.fail:
    stc
    ret

; Refuse to read or copy kernel bytes outside firmware-reported usable RAM.
; Both the low-memory BIOS staging buffer and the 1 MiB destination must be
; covered by an ACPI-valid usable E820 type-1 range before any disk read is attempted.
validate_load_ranges:
    mov eax, LOAD_BUFFER
    mov edx, LOAD_LIMIT
    call validate_usable_range
    jc .fail
    ; Check the sector-rounded disk transfer before the complete linked
    ; memory extent. The latter includes the NOBITS BSS tail cleared by
    ; entry.asm before any BSS-backed stack or global is used.
    mov eax, KERNEL_LOAD
    mov edx, KERNEL_LOAD + KERNEL_SECTORS * 512
    call validate_usable_range
    jc .fail
    mov eax, KERNEL_LOAD
    mov edx, KERNEL_MEMORY_END
    call validate_usable_range
    ret
.fail:
    stc
    ret

; Input: EAX=start, EDX=end (exclusive), both below 4 GiB.
; Success only when one ACPI-valid usable E820 type-1 entry covers the full range.
validate_usable_range:
    mov [range_start], eax
    mov [range_end], edx
    mov byte [range_covered], 0

    ; First require one ACPI-valid usable type-1 entry to cover the complete range.
    mov cx, [E820_BUFFER]
    mov si, E820_BUFFER + 4
.cover_next:
    test cx, cx
    jz .coverage_done
    mov eax, [si + 16]
    mov edx, [si + 20]
    call e820_classify_record
    jc .fail
    cmp eax, 1
    jne .cover_advance
    ; This boot path uses 32-bit physical addresses; a nonzero base high
    ; dword cannot cover the requested low-memory range.
    cmp dword [si + 4], 0
    jne .cover_advance
    mov eax, [si]
    cmp eax, [range_start]
    ja .cover_advance
    ; A nonzero length high dword necessarily extends beyond our <4 GiB end.
    mov edx, [si + 12]
    test edx, edx
    jnz .covered
    mov edx, [si + 8]
    add edx, [si]
    jc .covered
    cmp edx, [range_end]
    jae .covered
.cover_advance:
    add si, 24
    dec cx
    jmp .cover_next
.covered:
    mov byte [range_covered], 1
    jmp .cover_advance

.coverage_done:
    cmp byte [range_covered], 1
    jne .fail

    ; E820 maps can contain overlapping entries. A broad usable entry must
    ; not authorize bytes that another entry explicitly marks reserved or
    ; disabled. Treat non-usable, disabled, and error-log entries as reserved, matching the handoff map.
    mov cx, [E820_BUFFER]
    mov si, E820_BUFFER + 4
.reserved_next:
    test cx, cx
    jz .ok
    mov eax, [si + 16]
    mov edx, [si + 20]
    call e820_classify_record
    jc .fail
    cmp eax, 1
    je .reserved_advance
    ; Entries starting at/above 4 GiB cannot overlap this low-memory range.
    cmp dword [si + 4], 0
    jne .reserved_advance
    mov eax, [si]
    cmp eax, [range_end]
    jae .reserved_advance
    ; Empty ranges do not overlap anything.
    mov edx, [si + 12]
    test edx, edx
    jnz .fail
    mov edx, [si + 8]
    test edx, edx
    jz .reserved_advance
    add edx, eax
    jc .fail
    cmp edx, [range_start]
    ja .fail
.reserved_advance:
    add si, 24
    dec cx
    jmp .reserved_next
.fail:
    stc
    ret
.ok:
    clc
    ret

collect_edd_ata_path:
    cld
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov byte [ata_path_valid], 0
    mov word [ata_io_base], 0
    mov word [ata_ctrl_base], 0
    mov byte [ata_drive], 0
    mov byte [ata_host_bus], 0
    mov byte [ata_channel], 0
    mov dword [ata_pci_path], 0
    mov byte [edd_checksum_length], 0
    mov byte [edd_geometry_valid], 0
    mov dword [edd_sector_count_low], 0
    mov dword [edd_sector_count_high], 0
    mov word [edd_sector_size], 0

    ; Reserve the full 74-byte EDD 3.0 result (Phoenix=66, T13=74).
    ; Clear it before asking BIOS so truncated/partial results fail closed.
    mov di, EDD_BUFFER
    xor eax, eax
    mov cx, 37
    rep stosw
    mov word [EDD_BUFFER], 74
    mov si, EDD_BUFFER
    mov dl, [boot_drive]
    mov ah, 0x48
    int 0x13
    pushf
    pop ax
    cli
    mov dx, ax
    xor ax, ax
    mov ds, ax
    mov es, ax
    test dl, 1
    jnz .unavailable
    ; EDD 3.0 returns the legacy parameter-buffer length (normally 30),
    ; even when the caller supplied 74 bytes and the BIOS filled the extended
    ; device-path fields. The requested capacity is 74 (set above); validate
    ; the returned legacy minimum here, then validate path length/signature
    ; and checksum below instead of misreading this word as total bytes.
    cmp word [EDD_BUFFER], 26
    jb .unavailable
    ; EDD parameter table: total sectors at byte 16 (QWORD), logical
    ; bytes/sector at byte 24 (WORD). Retain only nonzero geometry.
    mov eax, [EDD_BUFFER + 16]
    or eax, [EDD_BUFFER + 20]
    jz .unavailable
    mov ax, [EDD_BUFFER + 24]
    test ax, ax
    jz .unavailable
    mov eax, [EDD_BUFFER + 16]
    mov [edd_sector_count_low], eax
    mov eax, [EDD_BUFFER + 20]
    mov [edd_sector_count_high], eax
    mov ax, [EDD_BUFFER + 24]
    mov [edd_sector_size], ax
    mov byte [edd_geometry_valid], 1
    cmp word [EDD_BUFFER + 30], 0xBEDD
    jne .unavailable
    cmp byte [EDD_BUFFER + 33], 0
    jne .unavailable
    cmp word [EDD_BUFFER + 34], 0
    jne .unavailable
    cmp byte [EDD_BUFFER + 32], 36
    je .phoenix_path
    cmp byte [EDD_BUFFER + 32], 44
    jne .unavailable
    ; The 74-byte capacity was supplied on entry. The returned size word is
    ; not the extended-path byte count (SeaBIOS/T13 leave it at 30).
    ; T13's second ATA device-path QWORD and reserved byte must be zero.
    cmp dword [EDD_BUFFER + 64], 0
    jne .unavailable
    cmp dword [EDD_BUFFER + 68], 0
    jne .unavailable
    cmp byte [EDD_BUFFER + 72], 0
    jne .unavailable
    mov byte [edd_checksum_length], 44
    jmp .path_format_valid
.phoenix_path:
    ; Phoenix's 66-byte caller capacity is also not the returned size.
    ; As with T13, the BIOS may return the legacy size (normally 30).
    cmp byte [EDD_BUFFER + 64], 0
    jne .unavailable
    mov byte [edd_checksum_length], 36
.path_format_valid:

    ; ATA interface may be on legacy ISA or PCI IDE compatibility mode.
    ; PCI mode is only a candidate here; the kernel verifies the exact PCI
    ; function class, channel programming interface, and I/O decode state.
    cmp dword [EDD_BUFFER + 40], 0x20415441 ; "ATA "
    je .interface_name_space_padded
    cmp dword [EDD_BUFFER + 40], 0x00415441 ; "ATA" + NUL
    jne .unavailable
    cmp dword [EDD_BUFFER + 44], 0
    jne .unavailable
    jmp .interface_name_valid
.interface_name_space_padded:
    cmp dword [EDD_BUFFER + 44], 0
    je .interface_name_valid
    cmp dword [EDD_BUFFER + 44], 0x20202020 ; space-padded "ATA     "
    jne .unavailable
.interface_name_valid:

    cmp dword [EDD_BUFFER + 36], 0x20415349 ; "ISA "
    je .isa_path
    cmp dword [EDD_BUFFER + 36], 0x20494350 ; "PCI "
    je .pci_path
    jmp .unavailable

.isa_path:
    ; ISA interface path: base I/O word + six reserved zero bytes.
    cmp dword [EDD_BUFFER + 50], 0
    jne .unavailable
    cmp word [EDD_BUFFER + 54], 0
    jne .unavailable
    mov ax, [EDD_BUFFER + 48]
    cmp ax, 0x1F0
    je .isa_primary
    cmp ax, 0x170
    je .isa_secondary
    jmp .unavailable
.isa_primary:
    mov byte [ata_channel], 0
    mov word [ata_ctrl_base], 0x3F6
    jmp .isa_path_valid
.isa_secondary:
    mov byte [ata_channel], 1
    mov word [ata_ctrl_base], 0x376
.isa_path_valid:
    mov byte [ata_host_bus], 1
    mov dword [ata_pci_path], 0
    mov [ata_io_base], ax
    jmp .interface_path_valid

.pci_path:
    ; Phoenix EDD does not define the PCI channel byte. Without it the
    ; primary/secondary mapping is ambiguous, so only T13's 44-byte path
    ; may authorize PCI IDE access.
    cmp byte [edd_checksum_length], 44
    jne .unavailable
    ; PCI interface path: bus, device, function, channel, reserved DWORD.
    cmp dword [EDD_BUFFER + 52], 0
    jne .unavailable
    mov al, [EDD_BUFFER + 49]
    cmp al, 31
    ja .unavailable
    mov al, [EDD_BUFFER + 50]
    cmp al, 7
    ja .unavailable
    mov al, [EDD_BUFFER + 51]
    cmp al, 1
    ja .unavailable
    mov [ata_channel], al
    mov byte [ata_host_bus], 2
    movzx eax, byte [EDD_BUFFER + 48]
    movzx ebx, byte [EDD_BUFFER + 49]
    shl ebx, 8
    or eax, ebx
    movzx ebx, byte [EDD_BUFFER + 50]
    shl ebx, 16
    or eax, ebx
    movzx ebx, byte [EDD_BUFFER + 51]
    shl ebx, 24
    or eax, ebx
    mov [ata_pci_path], eax
    cmp byte [ata_channel], 0
    je .pci_primary
    mov word [ata_io_base], 0x170
    mov word [ata_ctrl_base], 0x376
    jmp .interface_path_valid
.pci_primary:
    mov word [ata_io_base], 0x1F0
    mov word [ata_ctrl_base], 0x3F6

.interface_path_valid:

    ; ATA device path: 0=master, 1=slave; all remaining bytes are reserved.
    mov al, [EDD_BUFFER + 56]
    cmp al, 1
    ja .unavailable
    mov [ata_drive], al
    cmp dword [EDD_BUFFER + 57], 0
    jne .unavailable
    cmp word [EDD_BUFFER + 61], 0
    jne .unavailable
    cmp byte [EDD_BUFFER + 63], 0
    jne .unavailable

.checksum_start:
    ; Phoenix checksum covers bytes 30..65; T13 covers bytes 30..73.
    xor ax, ax
    mov si, EDD_BUFFER + 30
    movzx cx, byte [edd_checksum_length]
.checksum:
    add al, [si]
    inc si
    loop .checksum
    test al, al
    jnz .unavailable

    ; Direct ATA access is authorized only when EDD geometry was captured.
    cmp byte [edd_geometry_valid], 1
    jne .unavailable
    mov byte [ata_path_valid], 1
    clc
    ret
.unavailable:
    ; Never emit partially validated EDD fields with the valid flag clear.
    mov byte [ata_path_valid], 0
    mov word [ata_io_base], 0
    mov word [ata_ctrl_base], 0
    mov byte [ata_drive], 0
    mov byte [ata_host_bus], 0
    mov byte [ata_channel], 0
    mov dword [ata_pci_path], 0
    clc
    ret

build_boot_v1_info:
    ; Clear the complete fixed-size allocation (128-byte header + room for
    ; 34 map records). The actual map count may be smaller.
    mov di, BOOT_V1_BUFFER
    xor eax, eax
    mov cx, BOOT_V1_SIZE / 4
    rep stosd

    mov dword [BOOT_V1_BUFFER + 0], BOOT_V1_MAGIC
    mov word  [BOOT_V1_BUFFER + 4], 1
    mov word  [BOOT_V1_BUFFER + 6], 128
    mov dword [BOOT_V1_BUFFER + 8], BOOT_V1_SIZE
    mov dword [BOOT_V1_BUFFER + 12], 0
    mov dword [BOOT_V1_BUFFER + 16], BOOT_V1_BUFFER
    mov dword [BOOT_V1_BUFFER + 20], 0
    mov dword [BOOT_V1_BUFFER + 24], 128
    mov dword [BOOT_V1_BUFFER + 32], 24
    ; Opaque v1 boot-device descriptor preserves the validated EDD/ATA path.
    mov dword [BOOT_V1_BUFFER + 92], 944
    mov dword [BOOT_V1_BUFFER + 96], 56
    mov dword [BOOT_V1_BUFFER + 100], 1

    mov si, E820_BUFFER + 4
    mov cx, [E820_BUFFER]
    mov di, BOOT_V1_BUFFER + 128
    xor bp, bp
    mov dword [previous_end_low], 0
    mov dword [previous_end_high], 0
    mov byte [handoff_covered], 0

.next_record:
    test cx, cx
    jz .finished

    ; Cache the current 64-bit base, length, and exclusive end.
    mov eax, [si + 0]
    mov [map_base_low], eax
    mov eax, [si + 4]
    mov [map_base_high], eax
    mov eax, [si + 8]
    mov [map_length_low], eax
    mov eax, [si + 12]
    mov [map_length_high], eax
    mov eax, [map_length_low]
    or eax, [map_length_high]
    jz .fail

    ; Require monotonically ordered, non-overlapping E820 ranges.
    mov eax, [map_base_high]
    cmp eax, [previous_end_high]
    jb .fail
    ja .ordered
    mov eax, [map_base_low]
    cmp eax, [previous_end_low]
    jb .fail
.ordered:
    mov eax, [map_base_low]
    mov edx, [map_base_high]
    add eax, [map_length_low]
    adc edx, [map_length_high]
    jc .fail
    mov [map_end_low], eax
    mov [map_end_high], edx
    mov [previous_end_low], eax
    mov [previous_end_high], edx

    ; Error-log memory and every non-type-1 record remain reserved.
    mov eax, [si + 16]
    mov edx, [si + 20]
    call e820_classify_record
    jc .fail
    mov [map_type], eax
.class_ready:

    ; Determine whether this record intersects the handoff allocation.
    ; A partial intersection is malformed and is rejected rather than
    ; accidentally advertising only part of the block as reserved.
    mov eax, [map_base_high]
    test eax, eax
    jnz .emit_whole
    mov eax, [map_base_low]
    cmp eax, BOOT_V1_END
    jae .emit_whole
    mov eax, [map_end_high]
    test eax, eax
    jnz .overlap
    mov eax, [map_end_low]
    cmp eax, BOOT_V1_BUFFER
    jbe .emit_whole
.overlap:
    ; This record intersects [BOOT_V1_BUFFER, BOOT_V1_END). It must contain
    ; the complete allocation, and exactly one record may do so.
    mov eax, [map_base_high]
    test eax, eax
    jnz .fail
    mov eax, [map_base_low]
    cmp eax, BOOT_V1_BUFFER
    ja .fail
    mov eax, [map_end_high]
    test eax, eax
    jnz .contains
    mov eax, [map_end_low]
    cmp eax, BOOT_V1_END
    jb .fail
.contains:
    cmp byte [handoff_covered], 0
    jne .fail
    mov byte [handoff_covered], 1

    ; Reserved source records can be copied as-is. A usable source record is
    ; split so the complete handoff bytes become an explicit reserved range.
    cmp dword [map_type], 1
    jne .emit_whole

    ; Optional usable prefix: [record.base, BOOT_V1_BUFFER).
    mov eax, [map_base_low]
    cmp eax, BOOT_V1_BUFFER
    jae .emit_handoff
    mov [emit_base_low], eax
    mov eax, [map_base_high]
    mov [emit_base_high], eax
    mov eax, BOOT_V1_BUFFER
    sub eax, [map_base_low]
    mov [emit_length_low], eax
    mov dword [emit_length_high], 0
    mov dword [emit_type], 1
    call .emit_map_entry
    jc .fail

.emit_handoff:
    mov dword [emit_base_low], BOOT_V1_BUFFER
    mov dword [emit_base_high], 0
    mov dword [emit_length_low], BOOT_V1_SIZE
    mov dword [emit_length_high], 0
    mov dword [emit_type], 2
    call .emit_map_entry
    jc .fail

    ; Optional usable suffix: [BOOT_V1_END, record.end).
    mov eax, [map_end_high]
    test eax, eax
    jnz .suffix_present
    mov eax, [map_end_low]
    cmp eax, BOOT_V1_END
    jbe .record_done
.suffix_present:
    mov dword [emit_base_low], BOOT_V1_END
    mov dword [emit_base_high], 0
    mov eax, [map_end_low]
    sub eax, BOOT_V1_END
    mov [emit_length_low], eax
    mov eax, [map_end_high]
    sbb eax, 0
    mov [emit_length_high], eax
    mov dword [emit_type], 1
    call .emit_map_entry
    jc .fail
    jmp .record_done

.emit_whole:
    mov eax, [map_base_low]
    mov [emit_base_low], eax
    mov eax, [map_base_high]
    mov [emit_base_high], eax
    mov eax, [map_length_low]
    mov [emit_length_low], eax
    mov eax, [map_length_high]
    mov [emit_length_high], eax
    mov eax, [map_type]
    mov [emit_type], eax
    call .emit_map_entry
    jc .fail

.record_done:
    add si, 24
    dec cx
    jmp .next_record

.finished:
    cmp byte [handoff_covered], 1
    jne .fail
    test bp, bp
    jz .fail
    movzx eax, bp
    mov [BOOT_V1_BUFFER + 28], eax

    ; Serialize the native BIOS/EDD device descriptor as an opaque v1 blob.
    ; Its exact 56-byte v4 layout is validated by the kernel before ATA access.
    mov di, BOOT_V1_BUFFER + 944
    mov eax, 4
    stosd
    mov eax, 56
    stosd
    mov eax, 1
    stosd
    movzx eax, byte [boot_drive]
    stosd
    mov eax, 1
    cmp byte [ata_path_valid], 0
    je .no_ata_path_flag
    or eax, 2
.no_ata_path_flag:
    cmp byte [edd_geometry_valid], 1
    jne .no_edd_geometry_flag
    or eax, 4
.no_edd_geometry_flag:
    stosd
    movzx eax, word [ata_io_base]
    stosd
    movzx eax, word [ata_ctrl_base]
    stosd
    movzx eax, byte [ata_drive]
    stosd
    movzx eax, byte [ata_host_bus]
    stosd
    mov eax, [ata_pci_path]
    stosd
    ; Version 4 adds the EDD AH=48 geometry for IDENTIFY cross-check.
    mov eax, [edd_sector_count_low]
    stosd
    mov eax, [edd_sector_count_high]
    stosd
    movzx eax, word [edd_sector_size]
    stosd
    xor eax, eax
    stosd
    clc
    ret
.fail:
    stc
    ret

; Append one 24-byte wire memory-map record at ES:DI. BP is the bounded
; output count; the maximum is the 32 firmware records plus two split pieces.
.emit_map_entry:
    cmp bp, 34
    jae .emit_fail
    mov eax, [emit_base_low]
    stosd
    mov eax, [emit_base_high]
    stosd
    mov eax, [emit_length_low]
    stosd
    mov eax, [emit_length_high]
    stosd
    mov eax, [emit_type]
    stosd
    xor eax, eax
    stosd
    inc bp
    clc
    ret
.emit_fail:
    stc
    ret


load_kernel:
    mov eax, KERNEL_SECTORS
    cmp eax, 0
    je .fail
    xor eax, eax
    mov ax, KERNEL_LBA
    mov [current_lba_low], eax
    mov dword [current_lba_high], 0
    mov word [remaining], KERNEL_SECTORS

    mov word [load_segment], LOAD_BUFFER >> 4
    mov dword [kernel_copied_bytes], 0
.loop:
    mov ax, [remaining]
    cmp ax, LOAD_CHUNK_SECTORS
    jbe .chunk_ok
    mov ax, LOAD_CHUNK_SECTORS
.chunk_ok:
    mov [chunk_sectors], ax

    mov si, dap
    mov [dap_count], ax
    mov word [dap_offset], 0
    mov ax, [load_segment]
    mov [dap_segment], ax
    mov eax, [current_lba_low]
    mov [dap_lba_low], eax
    mov eax, [current_lba_high]
    mov [dap_lba_high], eax
    mov dl, [boot_drive]
    mov ah, 0x42
    int 0x13
    jc .fail
    DEBUG_CHAR 'D'

    mov ax, [chunk_sectors]
    sub [remaining], ax
    movzx eax, ax
    add [current_lba_low], eax
    adc dword [current_lba_high], 0

    ; Copy this bounded BIOS-read chunk to its final physical address before
    ; reusing the low-memory bounce buffer for the next chunk.
    call copy_chunk_to_kernel
    jc .fail
    DEBUG_CHAR 'E'
    movzx eax, word [chunk_sectors]
    shl eax, 9
    add [kernel_copied_bytes], eax

    cmp word [remaining], 0
    jne .loop

    clc
    ret
.fail:
    stc
    ret

fatal:
    mov si, error_msg
.print:
    lodsb
    test al, al
    jz .halt
    mov ah, 0x0E
    mov bh, 0
    int 0x10
    jmp .print
.halt:
    cli
    hlt
    jmp .halt

BITS 16

; Enter protected mode for one bounded copy, then return to real mode so
; BIOS INT 13h remains available for the next disk chunk.
copy_chunk_to_kernel:
    DEBUG_CHAR 'H'
    cli
    lgdt [gdt32.pointer]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp gdt32.code:copy_chunk_pm

BITS 32
copy_chunk_pm:
    mov dx, 0x00E9
    mov al, 'I'
    out dx, al
    mov ax, gdt32.data
    mov ds, ax
    mov es, ax
    ; Preserve the real-mode caller's stack and its return address. The
    ; call into copy_chunk_to_kernel already pushed that address at 0x7BFE;
    ; resetting ESP here would make the real-mode RET jump to garbage.
    mov ss, ax
    mov dx, 0x00E9
    mov al, 'J'
    out dx, al
    cld
    mov esi, LOAD_BUFFER
    mov edi, KERNEL_LOAD
    add edi, [kernel_copied_bytes]
    movzx ecx, word [chunk_sectors]
    shl ecx, 7
    rep movsd
    mov dx, 0x00E9
    mov al, 'K'
    out dx, al

    ; Enter a dedicated 16-bit protected-mode code segment before clearing
    ; CR0.PE. This makes CS.D=0 before the real-mode transition, so the CPU
    ; will decode the real-mode return stub as 16-bit code.
    db 0x66, 0xEA
    dw copy_chunk_pm16
    dw gdt32.code16

BITS 16
copy_chunk_pm16:
    ; Diagnostic markers are emitted before PE is cleared.
    mov dx, 0x00E9
    mov al, 'P'
    out dx, al
    mov dx, 0x00E9
    mov al, 'L'
    out dx, al

    ; In this 16-bit code segment, operand-size prefixes are explicit.
    mov eax, cr0
    and eax, 0xFFFFFFFE
    mov cr0, eax
    ; PE is now clear. The real-mode far jump must be the next instruction.
    db 0xEA
    dw copy_chunk_rm
    dw 0x0000

copy_chunk_rm:
    ; Stack-free marker: distinguishes a bad far-jump target from a stack
    ; problem in the real-mode return path. Do not use DEBUG_CHAR here because
    ; that macro pushes registers before SS has been reloaded.
    mov dx, 0x00E9
    mov al, 'M'
    out dx, al
    xor ax, ax
    ; Reload SS before any stack operation. The protected-mode data selector
    ; is still cached with SS.B=1 after PE is cleared. Loading real-mode SS=0
    ; restores 16-bit SP addressing while preserving the caller's SP value.
    mov ss, ax
    mov ds, ax
    mov es, ax
    mov dx, 0x00E9
    mov al, 'N'
    out dx, al
    sti
    clc
    ret

BITS 32
protected_entry:
    ; Reached only after every kernel chunk has been read and copied.
    mov dx, 0x00E9
    mov al, 'G'
    out dx, al
    mov ax, gdt32.data
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov esp, 0x9C00

    mov eax, BOOT_V1_MAGIC
    mov ebx, BOOT_V1_BUFFER
    ; The flat kernel begins with the 24-byte Multiboot2 header kept at the
    ; start of the image for GRUB compatibility. Native boot must enter the
    ; actual _start symbol immediately after that header.
    jmp KERNEL_LOAD + KERNEL_ENTRY_OFFSET

gdt32:
    dq 0
.code equ $-gdt32
    dq 0x00CF9A000000FFFF
.data equ $-gdt32
    dq 0x00CF92000000FFFF
.code16 equ $-gdt32
    dq 0x00009A000000FFFF
.pointer:
    dw $-gdt32-1
    dd gdt32

BITS 16
boot_drive db 0
ata_path_valid db 0
edd_geometry_valid db 0
edd_sector_count_low dd 0
edd_sector_count_high dd 0
edd_sector_size dw 0
edd_checksum_length db 0
ata_drive db 0
ata_host_bus db 0
ata_channel db 0
ata_pci_path dd 0
ata_io_base dw 0
ata_ctrl_base dw 0
remaining dw 0
chunk_sectors dw 0
load_segment dw 0
kernel_copied_bytes dd 0
current_lba_low dd 0
current_lba_high dd 0
range_start dd 0
range_end dd 0
range_covered db 0
handoff_covered db 0
map_base_low dd 0
map_base_high dd 0
map_length_low dd 0
map_length_high dd 0
map_end_low dd 0
map_end_high dd 0
previous_end_low dd 0
previous_end_high dd 0
map_type dd 0
emit_base_low dd 0
emit_base_high dd 0
emit_length_low dd 0
emit_length_high dd 0
emit_type dd 0

align 4
dap:
    db 0x10, 0
dap_count dw 0
dap_offset dw 0
dap_segment dw 0
dap_lba_low dd 0
dap_lba_high dd 0

error_msg db 'ProsenjitOS native bootloader error', 0

times 12288-($-start) db 0
