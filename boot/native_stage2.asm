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
%define E820_MAX_ENTRIES 32
%define E820_ENTRY_SIZE 24
%define E820_BUFFER_END (E820_BUFFER + 4 + E820_MAX_ENTRIES * E820_ENTRY_SIZE)
%define E820_PROBE_BUFFER 0x5400
%define E820_PROBE_END (E820_PROBE_BUFFER + E820_ENTRY_SIZE)
%define E820_NORMALIZED_ALT_BUFFER 0x5420
%define E820_NORMALIZED_CAPACITY 65
%define E820_NORMALIZED_ENTRY_SIZE 24
%define E820_NORMALIZED_BYTES (E820_NORMALIZED_CAPACITY * E820_NORMALIZED_ENTRY_SIZE)
%define E820_NORMALIZED_ALT_END (E820_NORMALIZED_ALT_BUFFER + E820_NORMALIZED_BYTES)
%define E820_BOUNDARY_BUFFER 0x6000
%define E820_BOUNDARY_CAPACITY 66
%define E820_BOUNDARY_BYTES (E820_BOUNDARY_CAPACITY * 8)
%define E820_NORMALIZED_BUFFER (E820_BOUNDARY_BUFFER + E820_BOUNDARY_BYTES)
%define E820_NORMALIZER_SCRATCH_END (E820_NORMALIZED_BUFFER + E820_NORMALIZED_BYTES)
%define EDD_BUFFER  0x5A40
%define EDD_BUFFER_END (EDD_BUFFER + 74)
%define BOOT_V1_BUFFER 0x6000
%define BOOT_V1_DEVICE_OFFSET (128 + E820_NORMALIZED_CAPACITY * E820_NORMALIZED_ENTRY_SIZE)
%define BOOT_V1_SIZE   (BOOT_V1_DEVICE_OFFSET + 56)
%define BOOT_V1_END    (BOOT_V1_BUFFER + BOOT_V1_SIZE)
%define BOOT_V1_MAGIC  0x31534F50

%if E820_BUFFER_END > E820_PROBE_BUFFER
    %error "E820 source buffer overlaps terminal overflow probe"
%endif
%if E820_PROBE_END > E820_NORMALIZED_ALT_BUFFER
    %error "E820 terminal probe overlaps alternate normalized bank"
%endif
%if E820_NORMALIZED_ALT_END > EDD_BUFFER
    %error "Alternate normalized bank overlaps retained EDD descriptor"
%endif
%if EDD_BUFFER_END > E820_BOUNDARY_BUFFER
    %error "EDD descriptor overlaps normalizer boundary scratch"
%endif
%if E820_NORMALIZER_SCRATCH_END > 0x8000
    %error "E820 normalizer scratch overlaps stage-2 load region"
%endif
%if BOOT_V1_END > E820_NORMALIZER_SCRATCH_END
    %error "Boot v1 allocation exceeds normalizer scratch extent"
%endif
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
    call e820_probe_policy_selftest
    jc fatal
    call e820_collector_selftest
    jc fatal

    ; Exercise the bounded reserved-wins canonicalizer before firmware input.
    ; collect_e820 overwrites the synthetic fixture before the real boot map.
    call e820_normalize_selftest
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

    ; Canonicalize arbitrary firmware order/overlaps with reserved-wins rules.
    call normalize_e820_map
    jc fatal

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
    ; The carry-set request must have been issued with a nonzero saved
    ; continuation token; never accept a first-call carry or BIOS garbage.
    cmp dword [e820_input_token], 0
    je .invalid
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
    mov dword [e820_input_token], 0
    call e820_carry_is_terminal
    jnc .fail
    mov bp, 1
    ; A valid previous continuation token is required for terminal CF.
    mov dword [e820_input_token], 1
    call e820_carry_is_terminal
    jc .fail
    mov dword [e820_input_token], 0
    pop bp
    clc
    ret
.fail:
    mov dword [e820_input_token], 0
    pop bp
    stc
    ret

; CF=1 only when the source map is full and firmware supplied a
; nonzero continuation token. The collector uses this to choose the separate
; terminal probe instead of writing a possible 33rd entry into E820_BUFFER.
e820_should_probe_terminal:
    cmp bp, E820_MAX_ENTRIES
    jne .no_probe
    test ebx, ebx
    jz .no_probe
    stc
    ret
.no_probe:
    clc
    ret

; Exercise the full-map probe decision without depending on BIOS firmware.
e820_probe_policy_selftest:
    push bp
    push ebx
    xor bp, bp
    xor ebx, ebx
    call e820_should_probe_terminal
    jc .fail
    mov bp, E820_MAX_ENTRIES - 1
    mov ebx, 1
    call e820_should_probe_terminal
    jc .fail
    mov bp, E820_MAX_ENTRIES
    xor ebx, ebx
    call e820_should_probe_terminal
    jc .fail
    mov ebx, 1
    call e820_should_probe_terminal
    jnc .fail
    pop ebx
    pop bp
    clc
    ret
.fail:
    pop ebx
    pop bp
    stc
    ret

e820_normalize_selftest:
    push ax
    push bx
    push cx
    push dx
    push di
    push si
    mov word [E820_BUFFER], 6
    mov di, E820_BUFFER + 4

    ; Unsorted usable range: [0x3000,0x5000).
    mov dword [di + 0], 0x3000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x2000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE

    ; Usable range [0x1000,0x4000), overlapping the reserved record below.
    mov dword [di + 0], 0x1000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x3000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE

    ; Reserved overlap [0x2000,0x3000) wins over usable memory.
    mov dword [di + 0], 0x2000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 2
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE

    ; Firmware says usable across the handoff. Normalizer must split it and
    ; mark [BOOT_V1_BUFFER, BOOT_V1_END) reserved.
    mov dword [di + 0], 0x6000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE

    ; Unknown type is reserved.
    mov dword [di + 0], 0x8000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 99
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE

    ; AddressRangeErrorLog makes this type-1 range reserved; it must coalesce
    ; with the adjacent unknown-type reserved interval above.
    mov dword [di + 0], 0x9000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 9

    call normalize_e820_map
    jc .fail
    cmp word [active_map_count], 6
    jne .fail
    mov si, [active_map_ptr]

    ; [0x1000,0x2000) usable.
    cmp dword [si + 0], 0x1000
    jne .fail
    cmp dword [si + 8], 0x1000
    jne .fail
    cmp dword [si + 16], 1
    jne .fail
    add si, E820_NORMALIZED_ENTRY_SIZE

    ; [0x2000,0x3000) reserved-wins.
    cmp dword [si + 0], 0x2000
    jne .fail
    cmp dword [si + 8], 0x1000
    jne .fail
    cmp dword [si + 16], 2
    jne .fail
    add si, E820_NORMALIZED_ENTRY_SIZE

    ; Adjacent usable source descriptors coalesce into [0x3000,0x5000).
    cmp dword [si + 0], 0x3000
    jne .fail
    cmp dword [si + 8], 0x2000
    jne .fail
    cmp dword [si + 16], 1
    jne .fail
    add si, E820_NORMALIZED_ENTRY_SIZE

    ; Handoff reservation is exact and split from the usable source range.
    cmp dword [si + 0], BOOT_V1_BUFFER
    jne .fail
    cmp dword [si + 8], BOOT_V1_SIZE
    jne .fail
    cmp dword [si + 16], 2
    jne .fail
    add si, E820_NORMALIZED_ENTRY_SIZE

    cmp dword [si + 0], BOOT_V1_END
    jne .fail
    cmp dword [si + 8], 0x930
    jne .fail
    cmp dword [si + 16], 1
    jne .fail
    add si, E820_NORMALIZED_ENTRY_SIZE

    ; The 0x5000..0x6000 gap is absent; adjacent reserved classifications
    ; at 0x8000 and 0x9000 are coalesced into one interval.
    cmp dword [si + 0], 0x8000
    jne .fail
    cmp dword [si + 8], 0x2000
    jne .fail
    cmp dword [si + 16], 2
    jne .fail

    ; Maximum-size fixture: 32 source records create 66 unique endpoints
    ; (including the two forced handoff endpoints) and exactly 65 output
    ; intervals. This also exercises the full handoff compaction/copy path.
    mov word [E820_BUFFER], E820_MAX_ENTRIES
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0x1000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1FF000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, E820_ENTRY_SIZE
    mov ebx, 0x10000
    mov cx, E820_MAX_ENTRIES - 1
.max_fragment:
    mov dword [di + 0], ebx
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 2
    mov dword [di + 20], 1
    add ebx, 0x2000
    add di, E820_ENTRY_SIZE
    loop .max_fragment

    call normalize_e820_map
    jc .fail
    cmp word [active_map_count], E820_NORMALIZED_CAPACITY
    jne .fail
    mov si, [active_map_ptr]
    cmp dword [si + 0], 0x1000
    jne .fail
    cmp dword [si + 8], 0x5000
    jne .fail
    add si, (E820_NORMALIZED_CAPACITY - 1) * E820_NORMALIZED_ENTRY_SIZE
    cmp dword [si + 0], 0x4D000
    jne .fail
    cmp dword [si + 8], 0x1B3000
    jne .fail
    cmp dword [si + 16], 1
    jne .fail

    ; The 65-entry map must fit and be copied into the final handoff exactly.
    call build_boot_v1_info
    jc .fail
    cmp dword [BOOT_V1_BUFFER], BOOT_V1_MAGIC
    jne .fail
    cmp dword [BOOT_V1_BUFFER + 8], BOOT_V1_SIZE
    jne .fail
    cmp word [BOOT_V1_BUFFER + 28], E820_NORMALIZED_CAPACITY
    jne .fail
    mov si, BOOT_V1_BUFFER + 128
    add si, (E820_NORMALIZED_CAPACITY - 1) * E820_NORMALIZED_ENTRY_SIZE
    cmp dword [si + 0], 0x4D000
    jne .fail
    cmp dword [si + 8], 0x1B3000
    jne .fail
    cmp dword [si + 16], 1
    jne .fail

    ; A reserved descriptor above 4 GiB must not be mistaken for coverage of
    ; the low-memory handoff block. The producer must fail without publishing
    ; the Boot Protocol magic when no low-memory reservation exists.
    mov word [active_map_count], 1
    mov di, [active_map_ptr]
    mov dword [di + 0], 0
    mov dword [di + 4], 1
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 2
    mov dword [di + 20], 0
    call build_boot_v1_info
    jnc .fail
    cmp dword [BOOT_V1_BUFFER], 0
    jne .fail

    ; The canonicalizer itself must reject malformed source descriptors and
    ; a firmware map that does not cover the forced handoff reservation. A
    ; failed normalization must not replace the previously active map.
    mov word [E820_BUFFER], 1
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0x1000
    mov dword [di + 4], 0
    mov dword [di + 8], 0
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    call normalize_e820_map
    jnc .fail
    cmp word [norm_output_count], 0
    jne .fail
    cmp word [active_map_ptr], E820_NORMALIZED_ALT_BUFFER
    jne .fail
    cmp word [active_map_count], 1
    jne .fail
    mov si, [active_map_ptr]
    cmp dword [si + 0], 0
    jne .fail
    cmp dword [si + 4], 1
    jne .fail
    cmp dword [si + 8], 0x1000
    jne .fail
    cmp dword [si + 12], 0
    jne .fail
    cmp dword [si + 16], 2
    jne .fail

    ; Reject a 64-bit exclusive-end wrap without publishing staged output.
    mov dword [di + 0], 0xFFFFFFFF
    mov dword [di + 4], 0xFFFFFFFF
    mov dword [di + 8], 1
    mov dword [di + 12], 0
    call normalize_e820_map
    jnc .fail
    cmp word [norm_output_count], 0
    jne .fail
    cmp word [active_map_ptr], E820_NORMALIZED_ALT_BUFFER
    jne .fail
    cmp word [active_map_count], 1
    jne .fail
    mov si, [active_map_ptr]
    cmp dword [si + 0], 0
    jne .fail
    cmp dword [si + 4], 1
    jne .fail
    cmp dword [si + 8], 0x1000
    jne .fail
    cmp dword [si + 12], 0
    jne .fail
    cmp dword [si + 16], 2
    jne .fail

    ; A descriptor that covers only the first part of the handoff cannot
    ; conceal a later gap. This fails after earlier intervals were staged.
    mov dword [di + 0], 0x1000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x5100
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    call normalize_e820_map
    jnc .fail
    cmp word [norm_output_count], 0
    jne .fail
    cmp word [active_map_ptr], E820_NORMALIZED_ALT_BUFFER
    jne .fail
    cmp word [active_map_count], 1
    jne .fail
    mov si, [active_map_ptr]
    cmp dword [si + 0], 0
    jne .fail
    cmp dword [si + 4], 1
    jne .fail
    cmp dword [si + 8], 0x1000
    jne .fail
    cmp dword [si + 12], 0
    jne .fail
    cmp dword [si + 16], 2
    jne .fail

    pop si
    pop di
    pop dx
    pop cx
    pop bx
    pop ax
    clc
    ret
.fail:
    pop si
    pop di
    pop dx
    pop cx
    pop bx
    pop ax
    stc
    ret


; Route the collector through a tiny BIOS-call seam. Normal boots execute
; the real INT 15h path; the boot-time selftest supplies deterministic firmware
; responses to exercise the collector's actual 32-entry/terminal-probe control flow.
e820_bios_call:
    cmp byte [e820_test_mode], 0
    jne .synthetic
    int 0x15
    ret
.synthetic:
    inc word [e820_test_calls]
    mov ax, [e820_test_calls]
    cmp ax, [e820_test_records]
    ja .extra_response

    ; Choose the continuation token before using EAX to synthesize the
    ; descriptor base; the record counter must not be compared after shifting.
    mov ebx, 1
    cmp ax, [e820_test_records]
    jne .token_selected
    cmp byte [e820_test_terminal_mode], 0
    jne .token_selected
    xor ebx, ebx
.token_selected:
    ; Return one valid, non-overlapping usable descriptor per call.
    movzx eax, word [e820_test_calls]
    shl eax, 12
    mov [di + 0], eax
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    mov eax, 0x534D4150
    mov ecx, 24
    clc
    ret

.extra_response:
    ; Mode 1 models a terminal carry with a nonzero input token. It must not
    ; alter the probe buffer; the collector must retain exactly 32 entries.
    cmp byte [e820_test_terminal_mode], 1
    je .terminal_carry
    ; Mode 2 models firmware returning a successful 33rd descriptor. The
    ; collector must reject it while keeping it out of the 32-entry source map.
    cmp byte [e820_test_terminal_mode], 2
    jne .terminal_carry
    mov dword [di + 0], 0x21000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    mov eax, 0x534D4150
    mov ecx, 24
    xor ebx, ebx
    clc
    ret
.terminal_carry:
    stc
    ret

; Exercise collect_e820 itself, not just its decision helper: short maps,
; exactly-full maps, terminal carry, and a successful 33rd response.
e820_collector_selftest:
    pushad
    mov byte [e820_test_mode], 1

    ; A short map terminates on EBX=0 without issuing a probe.
    mov word [e820_test_records], 3
    mov byte [e820_test_terminal_mode], 0
    mov word [e820_test_calls], 0
    call collect_e820
    jc .fail
    cmp word [E820_BUFFER], 3
    jne .fail
    cmp word [e820_test_calls], 3
    jne .fail

    ; Exactly 32 records with EBX=0 also terminate without a probe.
    mov word [e820_test_records], E820_MAX_ENTRIES
    mov byte [e820_test_terminal_mode], 0
    mov word [e820_test_calls], 0
    call collect_e820
    jc .fail
    cmp word [E820_BUFFER], E820_MAX_ENTRIES
    jne .fail
    cmp word [e820_test_calls], E820_MAX_ENTRIES
    jne .fail

    ; With a nonzero continuation token, a carry on the separate probe is a
    ; valid terminal form. Neither the source-map canary nor probe byte changes.
    mov byte [e820_test_terminal_mode], 1
    mov word [e820_test_calls], 0
    mov dword [E820_BUFFER_END], 0xA55A3CC3
    ; The collector seeds the extended-attribute dword before BIOS entry.
    ; Preserve canaries across the other 20 output bytes on terminal carry.
    mov dword [E820_PROBE_BUFFER + 0], 0x5AA5C33C
    mov dword [E820_PROBE_BUFFER + 4], 0x13579BDF
    mov dword [E820_PROBE_BUFFER + 8], 0x2468ACE0
    mov dword [E820_PROBE_BUFFER + 12], 0x0F1E2D3C
    mov dword [E820_PROBE_BUFFER + 16], 0x4B5A6978
    mov dword [E820_PROBE_BUFFER + 20], 0x88776655
    call collect_e820
    jc .fail
    cmp word [E820_BUFFER], E820_MAX_ENTRIES
    jne .fail
    cmp word [e820_test_calls], E820_MAX_ENTRIES + 1
    jne .fail
    cmp dword [E820_BUFFER_END], 0xA55A3CC3
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 0], 0x5AA5C33C
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 4], 0x13579BDF
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 8], 0x2468ACE0
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 12], 0x0F1E2D3C
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 16], 0x4B5A6978
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 20], 1
    jne .fail

    ; A successful 33rd record must fail closed. It is written only to the
    ; probe scratch; no 33rd descriptor may overwrite the source-map canary.
    mov byte [e820_test_terminal_mode], 2
    mov word [e820_test_calls], 0
    mov dword [E820_BUFFER_END], 0xA55A3CC3
    call collect_e820
    jnc .fail
    cmp word [e820_test_calls], E820_MAX_ENTRIES + 1
    jne .fail
    cmp dword [E820_BUFFER_END], 0xA55A3CC3
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 0], 0x21000
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 8], 0x1000
    jne .fail
    cmp dword [E820_PROBE_BUFFER + 16], 1
    jne .fail

    mov byte [e820_test_mode], 0
    popad
    clc
    ret
.fail:
    mov byte [e820_test_mode], 0
    popad
    stc
    ret

collect_e820:
    xor ebx, ebx
    mov di, E820_BUFFER + 4
    xor bp, bp
.next:
    ; Preserve the input token before BIOS; it may clobber EBX even on CF.
    mov [e820_input_token], ebx
    ; Partial 20..23-byte responses must not inherit stale extension bytes.
    mov dword [di + 20], 1
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    push bp
    call e820_bios_call
    pop bp
    ; On carry, ignore every output register and buffer byte from this call.
    jc .carry_done
    cmp eax, 0x534D4150
    jne .fail
    call e820_validate_record
    jc .fail
    ; A successful response after 32 accepted records is a real 33rd entry.
    ; The terminal probe uses separate scratch and can never overrun E820_BUFFER.
    cmp bp, E820_MAX_ENTRIES
    jae .fail
    inc bp
    add di, E820_ENTRY_SIZE
    call e820_should_probe_terminal
    jc .probe_terminal
    test ebx, ebx
    jz .done
    jmp .next
.probe_terminal:
    mov di, E820_PROBE_BUFFER
    jmp .next
.carry_done:
    ; CF is terminal only after at least one accepted record and a nonzero
    ; input continuation token. A first-call carry remains fatal.
    call e820_carry_is_terminal
    jc .fail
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

e820_record_usable:
    cmp dword [si + 16], 1
    jne .not_usable
    test dword [si + 20], 8
    jnz .not_usable
    clc
    ret
.not_usable:
    stc
    ret

; A carry is a valid terminal response only when at least one earlier record
; was accepted and this call was issued with a nonzero continuation token.

normalize_e820_map:
    pushad
    ; Never write into the currently published map. Choose the other bank;
    ; on failure, the old pointer, count, and records remain valid.
    mov ax, [active_map_ptr]
    cmp ax, E820_NORMALIZED_BUFFER
    je .select_alt_output
    cmp ax, E820_NORMALIZED_ALT_BUFFER
    je .select_primary_output
    mov word [norm_output_ptr], E820_NORMALIZED_BUFFER
    jmp .output_selected
.select_alt_output:
    mov word [norm_output_ptr], E820_NORMALIZED_ALT_BUFFER
    jmp .output_selected
.select_primary_output:
    mov word [norm_output_ptr], E820_NORMALIZED_BUFFER
.output_selected:
    mov word [norm_boundary_count], 0
    mov word [norm_output_count], 0
    mov cx, [E820_BUFFER]
    test cx, cx
    jz .fail
    cmp cx, E820_MAX_ENTRIES
    ja .fail
    mov si, E820_BUFFER + 4
.input_loop:
    test cx, cx
    jz .forced_bounds
    mov eax, [si + 8]
    or eax, [si + 12]
    jz .fail
    mov eax, [si]
    mov edx, [si + 4]
    add eax, [si + 8]
    adc edx, [si + 12]
    jc .fail
    mov [norm_add_low], eax
    mov [norm_add_high], edx
    call norm_add_boundary
    jc .fail
    mov eax, [si]
    mov [norm_add_low], eax
    mov eax, [si + 4]
    mov [norm_add_high], eax
    call norm_add_boundary
    jc .fail
    add si, E820_ENTRY_SIZE
    dec cx
    jmp .input_loop

.forced_bounds:
    ; Reserve the complete final handoff allocation. Its coverage is checked
    ; during the sweep, so firmware gaps cannot be hidden by this overlay.
    mov dword [norm_add_low], BOOT_V1_BUFFER
    mov dword [norm_add_high], 0
    call norm_add_boundary
    jc .fail
    mov dword [norm_add_low], BOOT_V1_END
    call norm_add_boundary
    jc .fail

    ; Bounded selection sort of the unique 64-bit endpoints.
    mov word [norm_i], 0
.sort_outer:
    mov ax, [norm_i]
    cmp ax, [norm_boundary_count]
    jae .sweep_start
    mov [norm_min], ax
    inc ax
    mov [norm_j], ax
.sort_inner:
    mov ax, [norm_j]
    cmp ax, [norm_boundary_count]
    jae .sort_swap
    mov bx, [norm_min]
    shl bx, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, bx
    mov eax, [di]
    mov edx, [di + 4]
    mov bx, [norm_j]
    shl bx, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, bx
    cmp dword [di + 4], edx
    jb .new_min
    ja .sort_next
    cmp dword [di], eax
    jae .sort_next
.new_min:
    mov ax, [norm_j]
    mov [norm_min], ax
.sort_next:
    inc word [norm_j]
    jmp .sort_inner
.sort_swap:
    mov ax, [norm_min]
    cmp ax, [norm_i]
    je .sort_advance
    mov bx, [norm_i]
    shl bx, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, bx
    mov eax, [di]
    mov edx, [di + 4]
    mov bx, [norm_min]
    shl bx, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, bx
    mov ebx, [di]
    mov ecx, [di + 4]
    mov [di], eax
    mov [di + 4], edx
    mov ax, [norm_i]
    shl ax, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, ax
    mov [di], ebx
    mov [di + 4], ecx
.sort_advance:
    inc word [norm_i]
    jmp .sort_outer

.sweep_start:
    mov word [norm_i], 0
.sweep:
    mov ax, [norm_i]
    inc ax
    cmp ax, [norm_boundary_count]
    jae .success
    mov bx, [norm_i]
    shl bx, 3
    mov di, E820_BOUNDARY_BUFFER
    add di, bx
    mov eax, [di]
    mov edx, [di + 4]
    mov [norm_cursor_low], eax
    mov [norm_cursor_high], edx
    add di, 8
    mov eax, [di]
    mov edx, [di + 4]
    mov [norm_next_low], eax
    mov [norm_next_high], edx
    mov byte [norm_covered], 0
    mov byte [norm_all_usable], 1
    mov byte [norm_forced], 0

    ; Is this elementary interval inside the forced handoff reservation?
    cmp dword [norm_cursor_high], 0
    jne .scan_sources
    mov eax, [norm_cursor_low]
    cmp eax, BOOT_V1_END
    jae .scan_sources
    cmp dword [norm_next_high], 0
    jne .forced_yes
    cmp dword [norm_next_low], BOOT_V1_BUFFER
    jbe .scan_sources
.forced_yes:
    mov byte [norm_forced], 1

.scan_sources:
    mov word [norm_j], 0
.source_scan:
    mov ax, [norm_j]
    cmp ax, [E820_BUFFER]
    jae .classify_interval
    mov bx, ax
    imul bx, E820_ENTRY_SIZE
    mov si, E820_BUFFER + 4
    add si, bx

    ; Descriptor base must be strictly below interval end.
    mov eax, [si + 4]
    cmp eax, [norm_next_high]
    jb .base_before_end
    ja .source_next
    mov eax, [si]
    cmp eax, [norm_next_low]
    jae .source_next
.base_before_end:
    ; Descriptor exclusive end must be strictly above interval start.
    mov eax, [si]
    mov edx, [si + 4]
    add eax, [si + 8]
    adc edx, [si + 12]
    jc .fail
    cmp edx, [norm_cursor_high]
    ja .overlaps
    jb .source_next
    cmp eax, [norm_cursor_low]
    jbe .source_next
.overlaps:
    mov byte [norm_covered], 1
    call e820_record_usable
    jnc .source_next
    mov byte [norm_all_usable], 0
.source_next:
    inc word [norm_j]
    jmp .source_scan

.classify_interval:
    cmp byte [norm_forced], 0
    je .not_forced
    cmp byte [norm_covered], 0
    je .fail
.not_forced:
    cmp byte [norm_covered], 0
    je .sweep_next
    mov dword [norm_type], 1
    cmp byte [norm_forced], 0
    jne .make_reserved
    cmp byte [norm_all_usable], 1
    je .emit_interval
.make_reserved:
    mov dword [norm_type], 2

.emit_interval:
    ; Compute interval length = next - cursor (64-bit).
    mov eax, [norm_next_low]
    mov edx, [norm_next_high]
    sub eax, [norm_cursor_low]
    sbb edx, [norm_cursor_high]
    mov [norm_length_low], eax
    mov [norm_length_high], edx

    ; Coalesce with the previous output when type and endpoint match.
    mov ax, [norm_output_count]
    test ax, ax
    jz .append_interval
    dec ax
    mov bx, ax
    imul bx, E820_NORMALIZED_ENTRY_SIZE
    mov di, [norm_output_ptr]
    add di, bx
    mov eax, [di + 16]
    cmp eax, [norm_type]
    jne .append_interval
    mov eax, [di]
    mov edx, [di + 4]
    add eax, [di + 8]
    adc edx, [di + 12]
    cmp edx, [norm_cursor_high]
    jne .append_interval
    cmp eax, [norm_cursor_low]
    jne .append_interval
    mov eax, [di + 8]
    mov edx, [di + 12]
    add eax, [norm_length_low]
    adc edx, [norm_length_high]
    mov [di + 8], eax
    mov [di + 12], edx
    jmp .sweep_next

.append_interval:
    cmp word [norm_output_count], E820_NORMALIZED_CAPACITY
    jae .fail
    mov ax, [norm_output_count]
    mov bx, ax
    imul bx, E820_NORMALIZED_ENTRY_SIZE
    mov di, [norm_output_ptr]
    add di, bx
    mov eax, [norm_cursor_low]
    mov [di], eax
    mov eax, [norm_cursor_high]
    mov [di + 4], eax
    mov eax, [norm_length_low]
    mov [di + 8], eax
    mov eax, [norm_length_high]
    mov [di + 12], eax
    mov eax, [norm_type]
    mov [di + 16], eax
    mov dword [di + 20], 0
    inc word [norm_output_count]

.sweep_next:
    inc word [norm_i]
    jmp .sweep

.success:
    cmp word [norm_output_count], 0
    je .fail
    mov ax, [norm_output_count]
    mov [active_map_count], ax
    mov ax, [norm_output_ptr]
    mov [active_map_ptr], ax
    popad
    clc
    ret
.fail:
    mov word [norm_output_count], 0
    popad
    stc
    ret

; Add a unique endpoint from norm_add_high:norm_add_low.
; The 66-entry array is fixed-size and every scan is bounded.

norm_add_boundary:
    push eax
    push edx
    push bx
    push cx
    push di
    mov eax, [norm_add_low]
    mov edx, [norm_add_high]
    mov cx, [norm_boundary_count]
    mov di, E820_BOUNDARY_BUFFER
.scan:
    test cx, cx
    jz .append
    cmp [di + 4], edx
    jne .next
    cmp [di], eax
    je .done
.next:
    add di, 8
    dec cx
    jmp .scan
.append:
    cmp word [norm_boundary_count], E820_BOUNDARY_CAPACITY
    jae .fail
    mov [di], eax
    mov [di + 4], edx
    inc word [norm_boundary_count]
.done:
    pop di
    pop cx
    pop bx
    pop edx
    pop eax
    clc
    ret
.fail:
    pop di
    pop cx
    pop bx
    pop edx
    pop eax
    stc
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
    ; The 65-entry mmap occupies [128, 1688). Keep the 56-byte EDD
    ; descriptor at the fixed non-overlapping tail [1688, 1744).
    ; The normalized staging bank may overlap the handoff allocation, so
    ; clear only the header before copying and clear the unused gap afterwards.
    mov di, BOOT_V1_BUFFER
    xor eax, eax
    mov cx, 128 / 4
    rep stosd

    mov word  [BOOT_V1_BUFFER + 4], 1
    mov word  [BOOT_V1_BUFFER + 6], 128
    mov dword [BOOT_V1_BUFFER + 8], BOOT_V1_SIZE
    mov dword [BOOT_V1_BUFFER + 16], BOOT_V1_BUFFER
    mov dword [BOOT_V1_BUFFER + 20], 0
    mov dword [BOOT_V1_BUFFER + 24], 128
    mov dword [BOOT_V1_BUFFER + 32], 24
    mov dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET
    mov dword [BOOT_V1_BUFFER + 96], 56
    mov dword [BOOT_V1_BUFFER + 100], 1

    mov ax, [active_map_ptr]
    cmp ax, E820_NORMALIZED_BUFFER
    je .map_pointer_valid
    cmp ax, E820_NORMALIZED_ALT_BUFFER
    jne .fail
.map_pointer_valid:
    mov ax, [active_map_count]
    test ax, ax
    jz .fail
    cmp ax, E820_NORMALIZED_CAPACITY
    ja .fail

    ; The forced-reserved overlay must cover the complete allocation.
    mov byte [handoff_covered], 0
    mov cx, [active_map_count]
    mov si, [active_map_ptr]
.scan_handoff:
    test cx, cx
    jz .handoff_checked
    cmp dword [si + 16], 2
    jne .next
    mov eax, [si + 4]
    test eax, eax
    jnz .next
    mov eax, [si]
    cmp eax, BOOT_V1_BUFFER
    ja .next
    mov eax, [si]
    mov edx, [si + 4]
    add eax, [si + 8]
    adc edx, [si + 12]
    jc .fail
    test edx, edx
    jnz .covered
    cmp eax, BOOT_V1_END
    jb .next
.covered:
    mov byte [handoff_covered], 1
.next:
    add si, E820_NORMALIZED_ENTRY_SIZE
    dec cx
    jmp .scan_handoff
.handoff_checked:
    cmp byte [handoff_covered], 1
    jne .fail

    ; Copy the normalized records down. Forward copying is safe when the
    ; source is the higher primary bank and the destination is lower.
    movzx eax, word [active_map_count]
    mov [BOOT_V1_BUFFER + 28], eax
    mov cx, [active_map_count]
    mov si, [active_map_ptr]
    mov di, BOOT_V1_BUFFER + 128
    movzx ecx, cx
    imul ecx, 6
    cld
    rep movsd

    ; Zero the unused mmap-to-device gap after the source map has been copied.
    mov ax, [active_map_count]
    imul ax, E820_NORMALIZED_ENTRY_SIZE
    add ax, 128
    mov di, BOOT_V1_BUFFER
    add di, ax
    mov cx, BOOT_V1_DEVICE_OFFSET
    sub cx, ax
    xor eax, eax
    rep stosb

    ; Serialize the validated BIOS EDD/ATA path as the opaque v1 v4 record.
    mov di, BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET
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
    mov eax, [edd_sector_count_low]
    stosd
    mov eax, [edd_sector_count_high]
    stosd
    movzx eax, word [edd_sector_size]
    stosd
    xor eax, eax
    stosd

    mov dword [BOOT_V1_BUFFER + 0], BOOT_V1_MAGIC
    clc
    ret
.fail:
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

; Bounded E820 canonicalizer state.
active_map_ptr dw E820_BUFFER + 4
active_map_count dw E820_BUFFER
norm_boundary_count dw 0
norm_output_count dw 0
norm_output_ptr dw E820_NORMALIZED_BUFFER
norm_i dw 0
norm_j dw 0
norm_min dw 0
norm_add_low dd 0
norm_add_high dd 0
norm_cursor_low dd 0
norm_cursor_high dd 0
norm_next_low dd 0
norm_next_high dd 0
norm_length_low dd 0
norm_length_high dd 0
norm_type dd 0
norm_covered db 0
norm_all_usable db 0
norm_forced db 0
e820_input_token dd 0
e820_test_mode db 0
e820_test_terminal_mode db 0
e820_test_records dw 0
e820_test_calls dw 0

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
