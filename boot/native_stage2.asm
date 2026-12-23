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
%if EDD_TEST_CASE = 0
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
    mov dword [si + 36], 0x00494350
    mov dword [si + 40], 0x00415441
    mov dword [si + 44], 0
    mov byte [si + 48], 0
    mov byte [si + 49], 2
    mov byte [si + 50], 1
    mov dword [si + 51], 0
    mov dword [si + 55], 0
    mov byte [si + 59], 0
    mov dword [si + 60], 0
    mov byte [si + 64], 0
%if EDD_TEST_CASE = 3
    mov byte [si + 49], 32
%endif
%if EDD_TEST_CASE = 7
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
    ; ACPI RSDP is an optional firmware table locator. Publish it only after
    ; signature/checksum validation and proof that E820 marks the full range reserved.
    call collect_acpi_rsdp
    DEBUG_CHAR 'B'
    ; EDD data is an optional firmware-local locator hint. Failure or lack
    ; of EDD support never prevents boot and never becomes device authority.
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
    ; E820 BIOSes may return either the legacy 20-byte record or the
    ; extended 24-byte record. Default the extension to enabled so a
    ; 20-byte response remains usable; a 24-byte response may override it.
    mov dword [di + 20], 1
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    ; Carry means the firmware failed this E820 request. If this happens
    ; after earlier records, the map is incomplete; never accept it as final.
    jc .fail
    cmp eax, 0x534D4150
    jne .fail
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

; Search the EBDA (first 1 KiB) and then the BIOS ROM window for an ACPI RSDP.
; Only a checksum-valid structure wholly covered by a reserved E820 entry is
; published. All physical addresses remain below 1 MiB in this real-mode scan.
collect_acpi_rsdp:
    pushad
    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov dword [acpi_rsdp_phys], 0
    mov dword [acpi_rsdp_size], 0

    mov ax, [0x040E]
    test ax, ax
    jz .bios_scan
    cmp ax, 0x8000
    jb .bios_scan
    cmp ax, 0xA000
    jae .bios_scan
    mov es, ax
    cmp byte [es:0], 1
    jb .bios_scan
    mov ax, es
    movzx eax, ax
    shl eax, 4
    add eax, 1024
    mov [rsdp_scan_end], eax
    xor di, di
    mov cx, 64
.ebda_loop:
    call check_rsdp_candidate
    jc .found
    add di, 16
    loop .ebda_loop

.bios_scan:
    mov dword [rsdp_scan_end], 0x00100000
    mov ax, 0xE000
    mov es, ax
    xor di, di
    mov bp, 2
.bios_segment:
    mov cx, 4096
.bios_loop:
    call check_rsdp_candidate
    jc .found
    add di, 16
    loop .bios_loop
    mov ax, es
    add ax, 0x1000
    mov es, ax
    xor di, di
    dec bp
    jnz .bios_segment
    jmp .done
.found:
    ; The candidate has already been copied into the handoff fields.
.done:
    pop es
    pop ds
    popad
    ret

; Check ES:DI for an RSDP, its legacy/extended checksums, scan-range bounds,
; and a single reserved E820 record covering the complete structure.
check_rsdp_candidate:
    pushad
    push es
    cmp dword [es:di], 0x20445352 ; "RSD "
    jne .not_found
    cmp dword [es:di + 4], 0x20525450 ; "PTR "
    jne .not_found

    xor ax, ax
    mov si, di
    mov cx, 20
.legacy_checksum:
    add al, [es:si]
    inc si
    loop .legacy_checksum
    test al, al
    jnz .not_found

    mov al, [es:di + 15]
    test al, al
    jz .legacy_size
    cmp al, 2
    jb .not_found
    mov eax, [es:di + 20]
    cmp eax, 36
    jb .not_found
    cmp eax, 4096
    ja .not_found
    cmp byte [es:di + 33], 0
    jne .not_found
    cmp byte [es:di + 34], 0
    jne .not_found
    cmp byte [es:di + 35], 0
    jne .not_found
    mov [rsdp_candidate_size], eax
    mov cx, ax
    xor ax, ax
    mov si, di
.extended_checksum:
    add al, [es:si]
    inc si
    loop .extended_checksum
    test al, al
    jnz .not_found
    jmp .range_check

.legacy_size:
    mov dword [rsdp_candidate_size], 20

.range_check:
    mov ax, es
    movzx eax, ax
    shl eax, 4
    movzx edx, di
    add eax, edx
    mov [rsdp_candidate_phys], eax
    mov edx, eax
    add edx, [rsdp_candidate_size]
    jc .not_found
    cmp edx, [rsdp_scan_end]
    ja .not_found
    call rsdp_range_reserved
    jnc .not_found

    mov eax, [rsdp_candidate_phys]
    mov [acpi_rsdp_phys], eax
    mov eax, [rsdp_candidate_size]
    mov [acpi_rsdp_size], eax
    pop es
    popad
    stc
    ret
.not_found:
    pop es
    popad
    clc
    ret

; CF=1 only if one enabled/reserved E820 record wholly covers the candidate.
rsdp_range_reserved:
    pushad
    mov eax, [rsdp_candidate_phys]
    mov edx, eax
    add edx, [rsdp_candidate_size]
    jc .not_reserved
    mov si, E820_BUFFER + 4
    mov cx, [E820_BUFFER]
.scan:
    test cx, cx
    jz .not_reserved
    cmp dword [si + 4], 0
    jne .next
    mov eax, [si + 0]
    cmp eax, [rsdp_candidate_phys]
    ja .next
    mov edx, [si + 0]
    add edx, [si + 8]
    mov ebp, [si + 4]
    adc ebp, [si + 12]
    test ebp, ebp
    jnz .end_covers
    mov eax, [rsdp_candidate_phys]
    add eax, [rsdp_candidate_size]
    cmp edx, eax
    jb .next
.end_covers:
    cmp dword [si + 16], 1
    jne .reserved
    test dword [si + 20], 1
    jz .reserved
.next:
    add si, 24
    dec cx
    jmp .scan
.reserved:
    popad
    stc
    ret
.not_reserved:
    popad
    clc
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
    DEBUG_CHAR 'e'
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
    jc .done
    cmp bx, 0xAA55
    jne .done
    test cx, 0x0001
    jz .done
    DEBUG_CHAR 'a'
    push ax
    push cx
    xor ax, ax
    mov ds, ax
    pop cx
    pop ax
    cmp ah, 0x21
    jb .done
    DEBUG_CHAR 'r'
    mov [edd_version], ah
    mov [edd_features], cx
    mov word [edd_params], 0x001E
    cmp byte [edd_version], 0x30
    jb .old_edd
    test word [edd_features], 0x0004
    jz .no_path_feature
    DEBUG_CHAR 'f'
    mov word [edd_params], 0x0042
    jmp .request_params
.old_edd:
    DEBUG_CHAR 'o'
    jmp .request_params
.no_path_feature:
    DEBUG_CHAR 'm'
.request_params:
    mov dl, [boot_drive]
    mov si, edd_params
    mov ah, 0x48
    BIOS_INT13
    jc .done
    push ax
    xor ax, ax
    mov ds, ax
    pop ax
    cmp word [edd_params], 0x001A
    jb .done
    DEBUG_CHAR 'h'
    mov al, [edd_params]
    DEBUG_HEX al
    mov ax, [edd_params + 24]
    cmp ax, 512
    jb .done
    cmp ax, 4096
    ja .done
    mov dx, ax
    dec dx
    test ax, dx
    jnz .done
    DEBUG_CHAR 'v'
    mov eax, [edd_params + 16]
    or eax, [edd_params + 20]
    jz .done
    DEBUG_CHAR 'n'
    mov byte [edd_valid], 1
    cmp byte [edd_version], 0x30
    jb .done
    test word [edd_features], 0x0004
    jz .done
    cmp word [edd_params], 0x0042
    jb .done
    DEBUG_CHAR 's'
    DEBUG_CHAR 'c'
    call validate_edd30_path
    cmp byte [edd_path_valid], 1
    jne .path_rejected
    DEBUG_CHAR 'p'
    jmp .done
.path_rejected:
    DEBUG_CHAR 'x'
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

; Restrict EDP3 publication to PCI + ATA/ATAPI/SCSI, whose fields are fully
; validated here and again by the kernel. Other paths safely fall back BED1.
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
    jne .invalid
    cmp byte [edd_params + 51], 0
    jne .invalid
    cmp dword [edd_params + 52], 0
    jne .invalid
    cmp byte [edd_params + 55], 0
    jne .invalid
    cmp byte [edd_params + 49], 31
    ja .invalid
    cmp byte [edd_params + 50], 7
    ja .invalid
    cmp dword [edd_params + 40], 0x00415441
    je .ata
    cmp dword [edd_params + 40], 0x50415441
    je .maybe_atapi
    cmp dword [edd_params + 40], 0x49534353
    je .scsi
    jmp .invalid
.maybe_atapi:
    cmp dword [edd_params + 44], 0x00000049
    jne .invalid
    cmp byte [edd_params + 56], 1
    ja .invalid
    cmp dword [edd_params + 58], 0
    jne .invalid
    cmp word [edd_params + 62], 0
    jne .invalid
    jmp .valid
.ata:
    cmp dword [edd_params + 44], 0
    jne .invalid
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
    jne .invalid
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
; Success only when one enabled E820 type-1 entry covers the full range.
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
    ; E820 extended attribute bit 0 marks an entry as enabled.
    test dword [si + 20], 1
    jz .advance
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
    ; ACPI RSDP is a validated firmware-physical range, not a kernel virtual pointer.
    mov eax, [acpi_rsdp_phys]
    mov [BOOT_V1_BUFFER + 80], eax
    mov dword [BOOT_V1_BUFFER + 84], 0
    mov eax, [acpi_rsdp_size]
    mov [BOOT_V1_BUFFER + 88], eax
    ; No modules or framebuffer are advertised. The optional BIOS EDD blob is filled below only when the firmware probe succeeds.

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

    ; Treat every non-type-1 or disabled E820 entry as reserved.
    mov dword [map_type], 2
    cmp dword [si + 16], 1
    jne .class_ready
    test dword [si + 20], 1
    jz .class_ready
    mov dword [map_type], 1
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
    DEBUG_CHAR '3'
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
    DEBUG_CHAR '1'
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
acpi_rsdp_phys dd 0
acpi_rsdp_size dd 0
rsdp_scan_end dd 0
rsdp_candidate_phys dd 0
rsdp_candidate_size dd 0
edd_valid db 0
edd_path_valid db 0
edd_version db 0
edd_features dw 0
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
