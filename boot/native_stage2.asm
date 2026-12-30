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
%macro DEBUG_HEX 1
    push ax
    push bx
    push dx
    mov al, %1
    mov bl, al
    shr al, 4
    and al, 0x0F
    cmp al, 9
    jbe %%hi_digit
    add al, 'A' - 10
    jmp %%hi_out
%%hi_digit:
    add al, '0'
%%hi_out:
    mov dx, 0x00E9
    out dx, al
    mov al, bl
    and al, 0x0F
    cmp al, 9
    jbe %%lo_digit
    add al, 'A' - 10
    jmp %%lo_out
%%lo_digit:
    add al, '0'
%%lo_out:
    out dx, al
    pop dx
    pop bx
    pop ax
%endmacro
%ifndef EDD_TEST_CASE
%define EDD_TEST_CASE 0
%endif
%macro BIOS_INT13 0
%ifdef EDD_TEST_HARNESS
    call mock_int13
%else
    int 0x13
%endif
%endmacro

%ifndef KERNEL_LBA
%define KERNEL_LBA 15
%endif
%ifndef KERNEL_SECTORS
%define KERNEL_SECTORS 1
%endif
%ifndef KERNEL_MEMORY_BYTES
%define KERNEL_MEMORY_BYTES (KERNEL_SECTORS * 512)
%endif
%ifndef KERNEL_BSS_START
%define KERNEL_BSS_START 0
%endif
%ifndef KERNEL_BSS_END
%define KERNEL_BSS_END 0
%endif

%define E820_BUFFER 0x5000
%define BOOT_V1_BUFFER 0x6000
%define BOOT_V1_SIZE   1008
%define BOOT_V1_DEVICE_OFFSET 944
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

%ifdef EDD_TEST_HARNESS
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov byte [boot_drive], 0x80
    call collect_bios_edd
    mov word [E820_BUFFER], 1
    mov dword [E820_BUFFER + 4], 0
    mov dword [E820_BUFFER + 8], 0
    mov dword [E820_BUFFER + 12], 0x00200000
    mov dword [E820_BUFFER + 16], 0
    mov dword [E820_BUFFER + 20], 1
    mov dword [E820_BUFFER + 24], 1
    call build_boot_v1_info
    jc test_fail
%if EDD_TEST_CASE = 0 || EDD_TEST_CASE = 1 || EDD_TEST_CASE = 15 || EDD_TEST_CASE = 17 || EDD_TEST_CASE = 18 || EDD_TEST_CASE = 20 || EDD_TEST_CASE = 21 || EDD_TEST_CASE = 22
    cmp dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 96], 60
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 100], 3
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET], 0x33504445
    jne test_fail
    cld
    mov si, edd_params + 30
    mov di, BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 24
    mov cx, 36
    repe cmpsb
    jne test_fail
%elif EDD_TEST_CASE = 4 || EDD_TEST_CASE = 5 || EDD_TEST_CASE = 8 || EDD_TEST_CASE = 9 || EDD_TEST_CASE = 10 || EDD_TEST_CASE = 11 || EDD_TEST_CASE = 12 || EDD_TEST_CASE = 13
    cmp dword [BOOT_V1_BUFFER + 92], 0
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 96], 0
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 100], 0
    jne test_fail
%else
    cmp dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 96], 32
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + 100], 2
    jne test_fail
    cmp dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET], 0x31444542
    jne test_fail
%if EDD_TEST_CASE = 14
    cmp byte [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 9], 0x21
    jne test_fail
%endif
%endif
    mov si, test_pass_message
    call test_print
    jmp test_halt
test_fail:
    mov si, test_fail_message
    call test_print
    jmp test_halt
test_print:
    lodsb
    test al, al
    jz .done
    mov dx, 0x00E9
    out dx, al
    jmp test_print
.done:
    ret
test_halt:
    ; QEMU isa-debug-exit ends each successful fixture immediately. The
    ; fallback HLT loop keeps the harness safe on machines without the device.
    mov dx, 0x00F4
    mov al, 0x10
    out dx, al
    cli
    hlt
    jmp test_halt
test_pass_message db 'EDD_FIXTURE_PASS', 0
test_fail_message db 'EDD_FIXTURE_FAIL', 0

; Deterministic firmware INT 13h model; production EDD parser/validator and
; Boot Protocol publisher above remain the actual Stage-2 assembly routines.
mock_int13:
    cmp ah, 0x41
    je .edd_check
    cmp ah, 0x48
    je .edd_params
    stc
    ret
.edd_check:
%if EDD_TEST_CASE = 8
    stc
    ret
%else
    mov bx, 0xAA55
%if EDD_TEST_CASE = 9
    mov bx, 0x1234
%endif
%if EDD_TEST_CASE = 6
    mov cx, 0x0001
%elif EDD_TEST_CASE = 10
    mov cx, 0x0000
%else
    mov cx, 0x0005
%endif
%if EDD_TEST_CASE = 5
    mov ah, 0x20
%elif EDD_TEST_CASE = 14
    mov ah, 0x21
%elif EDD_TEST_CASE = 20
    mov ah, 0x23
%else
    mov ah, 0x30
%endif
    clc
    ret
%endif
.edd_params:
%if EDD_TEST_CASE = 4
    stc
    ret
%else
%if EDD_TEST_CASE = 1 || EDD_TEST_CASE = 6 || EDD_TEST_CASE = 14
    mov word [si], 0x001E
%elif EDD_TEST_CASE = 11
    mov word [si], 0x0019
%else
    mov word [si], 0x0042
%endif
    mov dword [si + 16], 0x00010000
    mov dword [si + 20], 0
    mov word [si + 24], 512
%if EDD_TEST_CASE = 12
    mov dword [si + 16], 0
%endif
%if EDD_TEST_CASE = 13
    mov word [si + 24], 768
%endif
    mov word [si + 30], 0xBEDD
    mov byte [si + 32], 0x24
    mov word [si + 33], 0
    mov byte [si + 35], 0
%if EDD_TEST_CASE = 21 || EDD_TEST_CASE = 22
    mov dword [si + 40], 0x20415441
%else
    mov dword [si + 40], 0x00415441
%endif
    mov dword [si + 44], 0
%if EDD_TEST_CASE = 21 || EDD_TEST_CASE = 22
    mov dword [si + 44], 0x20202020
%endif
%if EDD_TEST_CASE = 17 || EDD_TEST_CASE = 18 || EDD_TEST_CASE = 19 || EDD_TEST_CASE = 22
%if EDD_TEST_CASE = 22
    mov dword [si + 36], 0x20415349
%else
    mov dword [si + 36], 0x00415349
%endif
%if EDD_TEST_CASE = 18
    mov word [si + 48], 0x0170
%elif EDD_TEST_CASE = 19
    mov word [si + 48], 0x01E8
%else
    mov word [si + 48], 0x01F0
%endif
    mov dword [si + 50], 0
    mov word [si + 54], 0
%else
%if EDD_TEST_CASE = 21
    mov dword [si + 36], 0x20494350
%else
    mov dword [si + 36], 0x00494350
%endif
    mov byte [si + 48], 0
    mov byte [si + 49], 2
    mov byte [si + 50], 1
    mov dword [si + 51], 0
%if EDD_TEST_CASE = 15
    mov byte [si + 51], 1
%elif EDD_TEST_CASE = 16
    mov byte [si + 51], 2
%endif
    mov dword [si + 55], 0
%endif
    mov byte [si + 59], 0
    mov dword [si + 60], 0
    mov byte [si + 64], 0
%if EDD_TEST_CASE = 3
    mov byte [si + 49], 32
%endif
%if EDD_TEST_CASE = 7 || EDD_TEST_CASE = 23
    mov word [si + 30], 0x1234
%endif
    push si
    add si, 30
    mov cx, 35
    xor al, al
.checksum:
    add al, [si]
    inc si
    loop .checksum
    neg al
    mov [si], al
    pop si
%if EDD_TEST_CASE = 2
    inc byte [si + 65]
%endif
    clc
    ret
%endif
%else
start:
    DEBUG_CHAR 'A'
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    mov [boot_drive], dl

    ; Gather the firmware E820 memory map before entering protected mode.
    call collect_e820
    jc fatal
    DEBUG_CHAR 'B'
    ; Optional BIOS EDD locator. Never use it as kernel block-device identity.
    call collect_bios_edd
    call validate_load_ranges
    jc fatal

    ; Build the fixed Boot Protocol v1 handoff. The allocation is fixed-size
    ; so its complete physical extent can be reserved in the E820-derived map.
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

%endif

collect_e820:
    xor ebx, ebx
    mov di, E820_BUFFER + 4
    xor bp, bp
.next:
    ; E820 response sizes are exact wire-format choices: legacy 20 bytes or
    ; extended 24 bytes. Reject every partial/oversized response, including
    ; 21-23 bytes, rather than silently discarding an ambiguous extension.
    mov dword [di + 20], 1
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    jc .fail
    cmp eax, 0x534D4150
    jne .fail
    cmp ecx, 20
    je .record_valid
    cmp ecx, 24
    jne .fail
    mov eax, [di + 20]
    test eax, 1
    jz .fail
    test eax, 6
    jnz .fail
    ; Bit 3 is the defined AddressRangeErrorLog attribute. Bits 31:4
    ; are reserved and must be zero for a valid 24-byte descriptor.
    test eax, 0xFFFFFFF0
    jnz .fail
    jmp .record_valid
.record_valid:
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
.fail:
    stc
    ret

; Refuse to read or copy kernel bytes outside firmware-reported usable RAM.
; The low-memory BIOS staging buffer and the complete linked kernel memory
; image (file payload plus BSS) must be covered by enabled E820 type-1 ranges.
; Collect the BIOS Enhanced Disk Drive locator without assuming that DL maps
; to any particular kernel block-device instance. AH=41h advertises EDD
; extensions; AH=48h returns the bounded drive-parameter table. Unsupported,
; malformed, or too-old firmware simply leaves the optional payload absent.
collect_bios_edd:
    push ax
    push bx
    push cx
    push dx
    push si
    push di
    push bp
    push ds
    push es
    mov byte [edd_valid], 0
    mov byte [edd_path_valid], 0

    xor ax, ax
    mov es, ax
    mov di, edd_params
    mov cx, 0x42
    cld
    rep stosb
    mov dl, [boot_drive]
    mov bx, 0x55AA
    mov ah, 0x41
    BIOS_INT13
    ; Capture the actual EDD capability response from the active SeaBIOS
    ; instance. AH=41h bit 2 controls whether AH=48h may return EDD3 paths.
    DEBUG_CHAR '1'
    DEBUG_HEX ah
    DEBUG_HEX cl
    DEBUG_HEX ch
    jc .done
    cmp bx, 0xAA55
    jne .done
    test cx, 0x0001
    jz .done

    push ax
    push cx
    xor ax, ax
    mov ds, ax
    pop cx
    pop ax
    ; EDD 2.0+ can still provide the legacy parameter table (BED1).
    ; Only EDD 2.3+ is eligible for the EDD3 path extension.
    cmp ah, 0x21
    jb .done

    mov [edd_version], ah
    mov [edd_features], cx
    mov word [edd_params], 0x001E
    ; The firmware's explicit path-information capability bit is authoritative.
    ; Some SeaBIOS builds report EDD 2.3 while still returning a complete,
    ; checksummed EDD3 path block from AH=48h. Validate its signature/length/checksum
    ; before publishing it; never infer a device from the legacy BED1 hint.
    test word [edd_features], 0x0004
    jz .request_params
    mov word [edd_params], 0x0042

.request_params:
    mov dl, [boot_drive]
    mov si, edd_params
    mov ah, 0x48
    BIOS_INT13
    ; Record returned parameter length and the 36-byte EDD3 device path
    ; region before validation, even when firmware returns only EDD1 data.
    DEBUG_CHAR '8'
    DEBUG_HEX ah
    DEBUG_HEX byte [edd_params]
    DEBUG_HEX byte [edd_params + 1]
    DEBUG_HEX byte [edd_params + 30]
    DEBUG_HEX byte [edd_params + 31]
    DEBUG_HEX byte [edd_params + 32]
    DEBUG_HEX byte [edd_params + 33]
    DEBUG_HEX byte [edd_params + 34]
    DEBUG_HEX byte [edd_params + 35]
    DEBUG_HEX byte [edd_params + 36]
    DEBUG_HEX byte [edd_params + 37]
    DEBUG_HEX byte [edd_params + 38]
    DEBUG_HEX byte [edd_params + 39]
    DEBUG_HEX byte [edd_params + 40]
    DEBUG_HEX byte [edd_params + 41]
    DEBUG_HEX byte [edd_params + 42]
    DEBUG_HEX byte [edd_params + 43]
    DEBUG_HEX byte [edd_params + 44]
    DEBUG_HEX byte [edd_params + 45]
    DEBUG_HEX byte [edd_params + 46]
    DEBUG_HEX byte [edd_params + 47]
    DEBUG_HEX byte [edd_params + 48]
    DEBUG_HEX byte [edd_params + 49]
    DEBUG_HEX byte [edd_params + 50]
    DEBUG_HEX byte [edd_params + 51]
    DEBUG_HEX byte [edd_params + 52]
    DEBUG_HEX byte [edd_params + 53]
    DEBUG_HEX byte [edd_params + 54]
    DEBUG_HEX byte [edd_params + 55]
    DEBUG_HEX byte [edd_params + 56]
    DEBUG_HEX byte [edd_params + 57]
    DEBUG_HEX byte [edd_params + 58]
    DEBUG_HEX byte [edd_params + 59]
    DEBUG_HEX byte [edd_params + 60]
    DEBUG_HEX byte [edd_params + 61]
    DEBUG_HEX byte [edd_params + 62]
    DEBUG_HEX byte [edd_params + 63]
    DEBUG_HEX byte [edd_params + 64]
    jc .done
    push ax
    xor ax, ax
    mov ds, ax
    pop ax
    cmp word [edd_params], 0x001A
    jb .done

    mov al, [edd_params]

    mov ax, [edd_params + 24]
    cmp ax, 512
    jb .done
    cmp ax, 4096
    ja .done
    mov dx, ax
    dec dx
    test ax, dx
    jnz .done

    mov eax, [edd_params + 16]
    or eax, [edd_params + 20]
    jz .done

    mov byte [edd_valid], 1
    cmp byte [edd_version], 0x23
    jb .done
    test word [edd_features], 0x0004
    jz .done
    ; AH=48h may report only the 0x001E base-table length even when
    ; the caller supplied 0x0042 bytes and firmware populated EDD3 at +0x1E.
    ; The EDD3 signature, declared path length, reserved bytes and checksum
    ; below validate the extension independently of this returned base size.
    cmp word [edd_params], 0x001E
    jb .done

    call validate_edd30_path
    cmp byte [edd_path_valid], 1
    jne .path_rejected

    jmp .done
.path_rejected:
    ; Preserve the real SeaBIOS EDD3 response for diagnosis. The fixture
    ; suite validates synthetic paths; this trace records the firmware's
    ; actual length, bus/interface, channel/base, device unit and checksum.
    DEBUG_CHAR 'R'
%assign edd_diag_offset 30
%rep 36
    DEBUG_HEX [edd_params + edd_diag_offset]
%assign edd_diag_offset edd_diag_offset + 1
%endrep

.done:
    pop es
    pop ds
    pop bp
    pop di
    pop si
    pop dx
    pop cx
    pop bx
    pop ax
    ret

; Publish only EDD3 paths that this kernel can resolve without guessing.
; PCI IDE uses BDF + channel; ISA ATA uses its explicit task-file base.
; Other host/interface combinations safely fall back to the firmware-local BED1.
validate_edd30_path:
    cmp word [edd_params + 30], 0xBEDD
    jne .invalid
    cmp byte [edd_params + 32], 0x24
    jne .invalid
    cmp word [edd_params + 33], 0
    jne .invalid
    cmp byte [edd_params + 35], 0
    jne .invalid
    cmp byte [edd_params + 64], 0
    jne .invalid
    mov si, edd_params + 30
    mov cx, 36
    xor al, al
.checksum:
    add al, [si]
    inc si
    loop .checksum
    test al, al
    jnz .invalid

    cmp dword [edd_params + 36], 0x00494350
    je .pci
    cmp dword [edd_params + 36], 0x20494350
    je .pci
    cmp dword [edd_params + 36], 0x00415349
    je .isa
    cmp dword [edd_params + 36], 0x20415349
    jne .invalid
.isa:
    ; ISA interface path contains a 16-bit I/O base followed by six zeros.
    ; Accept only the conventional primary/secondary ATA task-file bases.
    cmp dword [edd_params + 40], 0x00415441
    je .isa_ata
    cmp dword [edd_params + 40], 0x20415441
    jne .invalid
.isa_ata:
    cmp word [edd_params + 48], 0x01F0
    je .isa_base_valid
    cmp word [edd_params + 48], 0x0170
    jne .invalid
.isa_base_valid:
    cmp dword [edd_params + 50], 0
    jne .invalid
    cmp word [edd_params + 54], 0
    jne .invalid
    jmp .ata

.pci:
    ; PCI interface path: bus, slot, function, channel, then four reserved bytes.
    cmp byte [edd_params + 51], 1
    ja .invalid
    cmp dword [edd_params + 52], 0
    jne .invalid
    cmp byte [edd_params + 49], 31
    ja .invalid
    cmp byte [edd_params + 50], 7
    ja .invalid
    cmp dword [edd_params + 40], 0x00415441
    je .ata
    cmp dword [edd_params + 40], 0x20415441
    je .ata
    cmp dword [edd_params + 40], 0x50415441
    je .maybe_atapi
    cmp dword [edd_params + 40], 0x49534353
    je .scsi
    jmp .invalid
.maybe_atapi:
    cmp dword [edd_params + 44], 0x00000049
    je .atapi_fields_valid
    cmp dword [edd_params + 44], 0x20202049
    jne .invalid
.atapi_fields_valid:
    cmp byte [edd_params + 56], 1
    ja .invalid
    cmp dword [edd_params + 58], 0
    jne .invalid
    cmp word [edd_params + 62], 0
    jne .invalid
    jmp .valid
.ata:
    cmp dword [edd_params + 44], 0
    je .ata_fields_valid
    cmp dword [edd_params + 44], 0x20202020
    jne .invalid
.ata_fields_valid:
    cmp byte [edd_params + 56], 1
    ja .invalid
    cmp dword [edd_params + 57], 0
    jne .invalid
    cmp word [edd_params + 61], 0
    jne .invalid
    cmp byte [edd_params + 63], 0
    jne .invalid
    jmp .valid
.scsi:
    cmp dword [edd_params + 44], 0
    je .scsi_fields_valid
    cmp dword [edd_params + 44], 0x20202020
    jne .invalid
.scsi_fields_valid:
    cmp dword [edd_params + 57], 0
    jne .invalid
    cmp word [edd_params + 61], 0
    jne .invalid
    cmp byte [edd_params + 63], 0
    jne .invalid
.valid:
    mov byte [edd_path_valid], 1
    ret
.invalid:
    mov byte [edd_path_valid], 0
    ret
validate_load_ranges:
    mov eax, LOAD_BUFFER
    mov edx, LOAD_LIMIT
    call validate_usable_range
    jc .fail
    mov eax, KERNEL_LOAD
    mov edx, KERNEL_LOAD + KERNEL_MEMORY_BYTES
    call validate_usable_range
    ret
.fail:
    stc
    ret

; Input: EAX=start, EDX=end (exclusive), both below 4 GiB.
; Success only when one E820 type-1 entry covers the full range.
validate_usable_range:
    mov [range_start], eax
    mov [range_end], edx
    mov cx, [E820_BUFFER]
    mov si, E820_BUFFER + 4
.next:
    test cx, cx
    jz .fail
    cmp dword [si + 16], 1
    jne .advance
    ; AddressRangeErrorLog memory remains firmware-owned even when the
    ; descriptor's E820 type is 1; never place the loader/kernel there.
    test dword [si + 20], 8
    jnz .advance
    ; This boot path uses 32-bit physical addresses; a nonzero base high
    ; dword cannot cover the requested low-memory range.
    cmp dword [si + 4], 0
    jne .advance
    mov eax, [si]
    cmp eax, [range_start]
    ja .advance
    ; A nonzero length high dword necessarily extends beyond our <4 GiB end.
    mov edx, [si + 12]
    test edx, edx
    jnz .ok
    mov edx, [si + 8]
    add edx, [si]
    jc .ok
    cmp edx, [range_end]
    jae .ok
.advance:
    add si, 24
    dec cx
    jmp .next
.fail:
    stc
    ret
.ok:
    clc
    ret

; Build a native ProsenjitOS Boot Protocol v1 block at 0x6000.
; E820 records are required to be sorted and non-overlapping. The output map
; preserves every record, normalizes disabled/non-usable records to reserved,
; and splits the usable record containing the handoff into usable/reserved/
; usable pieces. This ensures the parser can prove the whole handoff allocation
; is firmware-reserved before the PMM accepts the map.
build_boot_v1_info:
    ; Clear the complete fixed-size allocation (128-byte header + room for
    ; 34 map records, a 60-byte EDP3 payload, and final 8-byte alignment).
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
    ; No modules, framebuffer, or ACPI copy are advertised. The optional EDD locator is appended after the maximum mmap extent.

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

    ; E820 extension attributes were validated during collection.
    ; AddressRangeErrorLog (bit 3) describes firmware-owned error-log memory;
    ; keep it reserved even when the source E820 type is 1.
    mov dword [map_type], 2
    test dword [si + 20], 8
    jnz .class_ready
    ; Preserve usable, ACPI reclaim, and ACPI NVS types; all others stay reserved.
    cmp dword [si + 16], 1
    je .type_usable
    cmp dword [si + 16], 3
    je .type_acpi_reclaim
    cmp dword [si + 16], 4
    je .type_acpi_nvs
    jmp .class_ready
.type_usable:
    mov dword [map_type], 1
    jmp .class_ready
.type_acpi_reclaim:
    mov dword [map_type], 3
    jmp .class_ready
.type_acpi_nvs:
    mov dword [map_type], 4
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

.emit_handoff:
    mov dword [emit_base_low], BOOT_V1_BUFFER
    mov dword [emit_base_high], 0
    mov dword [emit_length_low], BOOT_V1_SIZE
    mov dword [emit_length_high], 0
    mov dword [emit_type], 2
    call .emit_map_entry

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

    ; Prefer EDP3 only after full producer-side validation; otherwise retain
    ; the compatible BED1 locator. Both remain untrusted firmware hints.
    cmp byte [edd_valid], 1
    jne .no_edd
    mov dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET
    mov byte [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 6], 1
    mov byte [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 7], 1
    mov al, [boot_drive]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 8], al
    mov al, [edd_version]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 9], al
    mov ax, [edd_params + 24]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 10], ax
    mov ax, [edd_features]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 12], ax
    mov eax, [edd_params + 16]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 16], eax
    mov eax, [edd_params + 20]
    mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 20], eax
    cmp byte [edd_path_valid], 1
    jne .publish_bed1

    mov dword [BOOT_V1_BUFFER + 96], 60
    mov dword [BOOT_V1_BUFFER + 100], 3
    mov dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 0], 0x33504445
    mov word [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 4], 60
    mov si, edd_params + 30
    mov di, BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 24
    mov cx, 36
    cld
    rep movsb
    jmp .no_edd
.publish_bed1:

    mov dword [BOOT_V1_BUFFER + 96], 32
    mov dword [BOOT_V1_BUFFER + 100], 2
    mov dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 0], 0x31444542
    mov word [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 4], 32
.no_edd:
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

    ; Adversarial BSS initialization test: poison the complete linker
    ; BSS interval and place canaries immediately outside both boundaries.
    ; _start must clear every BSS byte without touching either canary.
    cld
    mov edi, KERNEL_BSS_START
    mov ecx, KERNEL_BSS_END - KERNEL_BSS_START
    mov al, 0xA5
    rep stosb
    mov byte [KERNEL_BSS_START - 1], 0x5A
    mov byte [KERNEL_BSS_END], 0xC3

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
edd_valid db 0
edd_version db 0
edd_features dw 0
edd_path_valid db 0
edd_params times 66 db 0
remaining dw 0
chunk_sectors dw 0
load_segment dw 0
kernel_copied_bytes dd 0
current_lba_low dd 0
current_lba_high dd 0
range_start dd 0
range_end dd 0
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
