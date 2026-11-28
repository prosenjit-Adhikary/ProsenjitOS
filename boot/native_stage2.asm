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

%define E820_BUFFER 0x5000
%define E820_MAX_ENTRIES 32
%define E820_ENTRY_SIZE 24
%define E820_BUFFER_END (E820_BUFFER + 4 + E820_MAX_ENTRIES * E820_ENTRY_SIZE)
%define E820_PROBE_BUFFER 0x5400
%define E820_PROBE_END (E820_PROBE_BUFFER + E820_ENTRY_SIZE)

; Canonical-normalizer workspace is staged inside the handoff allocation
; before publication. It is used only when no BIOS E820 call is active and
; remains off the real-mode stack and below the stage-2 load address.
%define E820_BOUNDARY_BUFFER 0x6000
%define E820_BOUNDARY_CAPACITY 66
%define E820_BOUNDARY_BYTES (E820_BOUNDARY_CAPACITY * 8)
%define E820_NORMALIZED_BUFFER (E820_BOUNDARY_BUFFER + E820_BOUNDARY_BYTES)
; A second output bank lets a failed normalization leave the active map intact.
; It fits between the overflow probe and the boundary array.
%define E820_NORMALIZED_ALT_BUFFER 0x5420
%define E820_NORMALIZED_CAPACITY 65
%define E820_NORMALIZED_ENTRY_SIZE 24
%define E820_NORMALIZED_BYTES (E820_NORMALIZED_CAPACITY * E820_NORMALIZED_ENTRY_SIZE)
%define E820_NORMALIZED_ALT_END (E820_NORMALIZED_ALT_BUFFER + E820_NORMALIZED_BYTES)
%define E820_NORMALIZER_SCRATCH_END (E820_NORMALIZED_BUFFER + E820_NORMALIZED_BYTES)

%define BOOT_V1_BUFFER 0x6000
%define BOOT_V1_SIZE   1688
%define BOOT_V1_END    (BOOT_V1_BUFFER + BOOT_V1_SIZE)
%define BOOT_V1_MAGIC  0x31534F50

; Assembly-time proof of the collector and canonicalizer scratch extents.
; Scratch intentionally aliases the final handoff allocation and is used only
; while stage-2 owns that memory, before the final handoff is published.
%if E820_BUFFER_END > E820_PROBE_BUFFER
    %error "E820 source buffer overlaps the terminal overflow probe"
%endif
%if E820_PROBE_END > E820_NORMALIZED_ALT_BUFFER
    %error "E820 terminal probe overlaps alternate normalized output"
%endif
%if E820_NORMALIZED_ALT_END > E820_BOUNDARY_BUFFER
    %error "E820 alternate normalized output overlaps boundary scratch"
%endif
%if E820_PROBE_END > E820_BOUNDARY_BUFFER
    %error "E820 terminal probe overlaps normalizer scratch"
%endif
%if E820_NORMALIZER_SCRATCH_END > 0x8000
    %error "E820 normalizer scratch overlaps stage-2 code/load region"
%endif
%if E820_NORMALIZED_BUFFER != (E820_BOUNDARY_BUFFER + E820_BOUNDARY_BYTES)
    %error "E820 normalizer boundary/output staging layout is inconsistent"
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

    ; Exercise the bounded response validator with malformed and legacy inputs
    ; before trusting firmware-provided E820 records.
    call e820_response_selftest
    jc fatal
    DEBUG_CHAR 'S'
    call e820_normalize_selftest
    jc fatal
    DEBUG_CHAR 'T'

    ; Gather the firmware E820 memory map before entering protected mode.
    call collect_e820
    jc fatal
    DEBUG_CHAR 'E'
    call normalize_e820_map
    jc fatal
    DEBUG_CHAR 'N'
    DEBUG_CHAR 'B'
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

collect_e820:
    xor ebx, ebx
    mov di, E820_BUFFER + 4
    xor bp, bp
.next:
    ; The 32-entry staging buffer includes a complete 24-byte slot per entry.
    ; Reset the optional extension before each call so a 20-byte response is
    ; deterministic even if firmware leaves the rest of the slot untouched.
    mov dword [di + 20], 1
    mov [e820_input_token], ebx
    mov eax, 0xE820
    mov edx, 0x534D4150
    mov ecx, 24
    int 0x15
    ; On carry, ignore all returned registers and buffer bytes. ACPI permits
    ; the final record to have been returned on the previous iteration.
    mov [e820_returned_size], ecx
    jc .carry
    cmp eax, 0x534D4150
    jne .fail
    mov ecx, [e820_returned_size]
    call e820_validate_response
    jc .fail
    ; A successful extra response is an actual 33rd record and cannot fit.
    ; The one-record probe uses separate scratch so even malformed firmware
    ; cannot write beyond the fixed E820 staging buffer.
    cmp bp, 32
    jae .fail
    inc bp
    add di, 24
    test ebx, ebx
    jz .done
    cmp bp, 32
    jae .probe_terminal
    jmp .next
.probe_terminal:
    mov di, E820_PROBE_BUFFER
    jmp .next
.carry:
    call e820_terminal_carry_check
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

; Input: ECX=BIOS returned record size, DS:DI=24-byte record slot.
; ECX 20..23 is treated as the legacy 20-byte prefix; any partial extension
; bytes are discarded. A complete 24-byte extension must satisfy the ACPI 6.6
; defined attribute bits: bit 0 set and bits 2:1 clear.
e820_validate_response:
    cmp ecx, 20
    jb .invalid
    cmp ecx, 24
    ja .invalid
    cmp cx, 24
    je .extended
    mov dword [di + 20], 1
    clc
    ret
.extended:
    test dword [di + 20], 1
    jz .invalid
    test dword [di + 20], 6
    jnz .invalid
    ; Bit 3 is the defined hardware-error-log attribute. Bits 31:4 are
    ; reserved and rejected so unknown attributes never become allocatable.
    test dword [di + 20], 0xFFFFFFF0
    jnz .invalid
    clc
    ret
.invalid:
    stc
    ret

; Return CF=0 only for a conventional usable-RAM record. A type-1 range
; carrying AddressRangeErrorLog (extended-attribute bit 3) is reserved for
; hardware error logging and must never be used for the kernel or PMM.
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
e820_terminal_carry_check:
    test bp, bp
    jz .invalid
    cmp dword [e820_input_token], 0
    je .invalid
    clc
    ret
.invalid:
    stc
    ret

; Boot-time regression assertions exercise the same validator and carry gate
; used by collect_e820. Scratch at 0x5400 lies outside the 32-entry map buffer.
e820_response_selftest:
    push ax
    push bp
    push cx
    push di
    push si
    mov di, E820_PROBE_BUFFER

    ; The mandatory 20-byte prefix is the minimum accepted size.
    xor ecx, ecx
    call e820_validate_response
    jnc .fail
    mov ecx, 19
    call e820_validate_response
    jnc .fail
    mov ecx, 20
    mov dword [di + 20], 0xA5A5A5A5
    call e820_validate_response
    jc .fail
    cmp dword [di + 20], 1
    jne .fail

    ; Partial extensions must be ignored and overwritten with the legacy
    ; default rather than leaking partially written attribute bytes.
    mov ecx, 21
    mov dword [di + 20], 0xA5A5A5A5
    call e820_validate_response
    jc .fail
    cmp dword [di + 20], 1
    jne .fail
    mov ecx, 22
    mov dword [di + 20], 0xA5A5A5A5
    call e820_validate_response
    jc .fail
    cmp dword [di + 20], 1
    jne .fail
    mov ecx, 23
    mov dword [di + 20], 0xA5A5A5A5
    call e820_validate_response
    jc .fail
    cmp dword [di + 20], 1
    jne .fail

    ; A complete extension accepts bit 0 alone and rejects missing bit 0,
    ; reserved bits 1:2, and responses larger than the supplied slot.
    mov ecx, 24
    mov dword [di + 20], 1
    call e820_validate_response
    jc .fail
    mov dword [di + 20], 0
    call e820_validate_response
    jnc .fail
    mov dword [di + 20], 2
    call e820_validate_response
    jnc .fail
    mov dword [di + 20], 4
    call e820_validate_response
    jnc .fail

    ; AddressRangeErrorLog is a valid descriptor attribute, but the range is
    ; reserved even when the E820 type field says type 1.
    mov dword [di + 20], 9
    call e820_validate_response
    jc .fail
    mov dword [di + 16], 1
    mov si, di
    call e820_record_usable
    jnc .fail
    mov dword [di + 20], 1
    call e820_record_usable
    jc .fail
    mov dword [di + 16], 2
    call e820_record_usable
    jnc .fail

    ; Unknown reserved attribute bits are rejected rather than propagated.
    mov dword [di + 16], 1
    mov dword [di + 20], 0x11
    call e820_validate_response
    jnc .fail
    mov dword [di + 20], 0x80000001
    call e820_validate_response
    jnc .fail
    mov ecx, 25
    call e820_validate_response
    jnc .fail
    mov ecx, 0x10000014
    call e820_validate_response
    jnc .fail

    ; CF is accepted only after an accepted record and nonzero input token.
    mov bp, 1
    mov dword [e820_input_token], 1
    call e820_terminal_carry_check
    jc .fail
    mov dword [e820_input_token], 0
    call e820_terminal_carry_check
    jnc .fail
    mov bp, 0
    mov dword [e820_input_token], 1
    call e820_terminal_carry_check
    jnc .fail

    ; A reserved descriptor overlapping a requested low-memory range must
    ; veto an otherwise covering usable descriptor before any disk I/O.
    mov dword [range_start], 0x700
    mov dword [range_end], 0xA00
    mov word [E820_BUFFER], 2
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, 24
    mov dword [di + 0], 0x800
    mov dword [di + 4], 0
    mov dword [di + 8], 0x100
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 9
    mov eax, 0x700
    mov edx, 0xA00
    call validate_usable_range
    jnc .fail
    mov word [E820_BUFFER], 1
    mov eax, 0x700
    mov edx, 0xA00
    call validate_usable_range
    jc .fail

    ; Adjacent usable records must jointly cover a requested range.
    mov word [E820_BUFFER], 2
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0x700
    mov dword [di + 4], 0
    mov dword [di + 8], 0x100
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, 24
    mov dword [di + 0], 0x800
    mov dword [di + 4], 0
    mov dword [di + 8], 0x200
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    mov eax, 0x700
    mov edx, 0xA00
    call validate_usable_range
    jc .fail

    ; A one-byte hole must not be bridged by the coverage walk.
    mov dword [di + 0], 0x801
    mov dword [di + 8], 0x1FF
    mov eax, 0x700
    mov edx, 0xA00
    call validate_usable_range
    jnc .fail

    ; Nor may an adjacent reserved record complete usable coverage.
    mov dword [di + 0], 0x800
    mov dword [di + 16], 2
    mov eax, 0x700
    mov edx, 0xA00
    call validate_usable_range
    jnc .fail

    ; Exercise the full pre-disk-I/O map preflight with a valid broad usable
    ; descriptor, then reject unsorted, overlapping, zero-length and wrapping
    ; 64-bit source ranges before either load-range check can run.
    mov word [E820_BUFFER], 1
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0
    mov dword [di + 4], 0
    mov dword [di + 8], 0x200000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    call validate_load_ranges
    jc .fail

    mov word [E820_BUFFER], 2
    mov di, E820_BUFFER + 4
    mov dword [di + 0], 0x2000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    add di, 24
    mov dword [di + 0], 0x1000
    mov dword [di + 4], 0
    mov dword [di + 8], 0x1000
    mov dword [di + 12], 0
    mov dword [di + 16], 1
    mov dword [di + 20], 1
    call validate_load_ranges
    jnc .fail

    ; Overlap is also rejected by the current fail-closed source-map gate.
    mov dword [di - 24 + 0], 0x1000
    mov dword [di - 24 + 8], 0x2000
    mov dword [di + 0], 0x2000
    mov dword [di + 8], 0x1000
    call validate_load_ranges
    jnc .fail

    ; A zero-length descriptor cannot participate in the canonical map.
    mov word [E820_BUFFER], 1
    mov dword [di - 24 + 0], 0
    mov dword [di - 24 + 8], 0
    call validate_load_ranges
    jnc .fail

    ; Checked exclusive-end arithmetic must reject UINT64_MAX + 1.
    mov dword [di - 24 + 0], 0xFFFFFFFF
    mov dword [di - 24 + 4], 0xFFFFFFFF
    mov dword [di - 24 + 8], 1
    mov dword [di - 24 + 12], 0
    call validate_load_ranges
    jnc .fail

    clc
    jmp .return
.fail:
    stc
.return:
    pop si
    pop di
    pop cx
    pop bp
    pop ax
    ret

; Refuse to read or copy kernel bytes outside firmware-reported usable RAM.
; Both the low-memory BIOS staging buffer and the 1 MiB destination must be
; covered by an enabled E820 type-1 range before any disk read is attempted.
validate_load_ranges:
    ; The active map is canonical, sorted, disjoint, and reserved-wins.
    ; Validate its bounded shape before authorizing either BIOS load range.
    mov cx, [active_map_count]
    cmp word [active_map_ptr], E820_BUFFER + 4
    jne .count_ready
    mov cx, [E820_BUFFER]
.count_ready:
    test cx, cx
    jz .fail
    mov si, [active_map_ptr]
    mov dword [previous_end_low], 0
    mov dword [previous_end_high], 0
.validate:
    test cx, cx
    jz .source_valid
    mov eax, [si + 8]
    or eax, [si + 12]
    jz .fail
    mov eax, [si]
    mov edx, [si + 4]
    add eax, [si + 8]
    adc edx, [si + 12]
    jc .fail
    mov ebx, [si + 4]
    cmp ebx, [previous_end_high]
    jb .fail
    ja .ordered
    mov ebx, [si]
    cmp ebx, [previous_end_low]
    jb .fail
.ordered:
    mov [previous_end_low], eax
    mov [previous_end_high], edx
    add si, 24
    dec cx
    jmp .validate
.source_valid:
    mov eax, LOAD_BUFFER
    mov edx, LOAD_LIMIT
    call validate_usable_range
    jc .fail
    mov eax, KERNEL_LOAD
    mov edx, KERNEL_LOAD + KERNEL_SECTORS * 512
    call validate_usable_range
    ret
.fail:
    stc
    ret

; Input: SI points to an E820 record; range_start/range_end are low
; 32-bit exclusive bounds. CF=1 when this record intersects that range.
e820_record_overlaps_low_range:
    cmp dword [si + 4], 0
    jne .no
    mov eax, [si]
    cmp eax, [range_end]
    jae .no
    mov edx, [si + 12]
    test edx, edx
    jnz .yes
    mov edx, [si + 8]
    add edx, [si]
    jc .yes
    cmp edx, [range_start]
    jbe .no
.yes:
    stc
    ret
.no:
    clc
    ret

; Input: EAX=start, EDX=end (exclusive), both below 4 GiB.
; Complete coverage may cross adjacent canonical usable intervals; reserved
; overlap and every gap are rejected.
validate_usable_range:
    mov [range_start], eax
    mov [range_end], edx
    mov eax, [range_start]
    mov [range_cursor], eax
    mov cx, [active_map_count]
    cmp word [active_map_ptr], E820_BUFFER + 4
    jne .reserved_count_ready
    mov cx, [E820_BUFFER]
.reserved_count_ready:
    mov si, [active_map_ptr]
.check_reserved:
    test cx, cx
    jz .check_coverage
    call e820_record_usable
    jnc .reserved_advance
    call e820_record_overlaps_low_range
    jc .fail
.reserved_advance:
    add si, 24
    dec cx
    jmp .check_reserved
.check_coverage:
    mov cx, [active_map_count]
    cmp word [active_map_ptr], E820_BUFFER + 4
    jne .coverage_count_ready
    mov cx, [E820_BUFFER]
.coverage_count_ready:
    mov si, [active_map_ptr]
.coverage_next:
    test cx, cx
    jz .coverage_done
    call e820_record_usable
    jc .coverage_advance
    cmp dword [si + 4], 0
    jne .coverage_advance
    mov eax, [si]
    cmp eax, [range_cursor]
    ja .coverage_advance
    mov edx, [si + 12]
    test edx, edx
    jnz .coverage_complete
    mov edx, [si + 8]
    add edx, [si]
    jc .coverage_complete
    cmp edx, [range_cursor]
    jbe .coverage_advance
    cmp edx, [range_end]
    jae .coverage_complete
    mov [range_cursor], edx
    jmp .coverage_advance
.coverage_complete:
    mov eax, [range_end]
    mov [range_cursor], eax
.coverage_advance:
    add si, 24
    dec cx
    jmp .coverage_next
.coverage_done:
    mov eax, [range_cursor]
    cmp eax, [range_end]
    jb .fail
    clc
    ret
.fail:
    stc
    ret

; Bounded native BIOS E820 canonicalizer.
; Input: E820_BUFFER source records (max 32). Output is staged in the
; inactive normalized bank and becomes active only after complete success.
; 66 64-bit boundaries cover 64 source endpoints plus handoff endpoints.

; Exercise the real assembly canonicalizer with an unsorted overlapping map.
; The fixture covers reserved-wins, gaps, unknown types, AddressRangeErrorLog,
; handoff splitting, and adjacent-output coalescing. collect_e820 overwrites
; this synthetic source map before the real firmware map is normalized.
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
    cmp dword [si + 8], 0x968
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

; Build the Boot Protocol v1 handoff from the fully normalized map. The
; normalizer has already overlaid the complete handoff interval as reserved.
build_boot_v1_info:
    ; Clear only the 128-byte header: the staged normalized records overlap
    ; the final handoff's record area and must remain intact until copied down.
    mov di, BOOT_V1_BUFFER
    xor eax, eax
    mov cx, 128 / 4
    rep stosd
    mov word  [BOOT_V1_BUFFER + 4], 1
    mov word  [BOOT_V1_BUFFER + 6], 128
    mov dword [BOOT_V1_BUFFER + 8], BOOT_V1_SIZE
    mov dword [BOOT_V1_BUFFER + 16], BOOT_V1_BUFFER
    mov dword [BOOT_V1_BUFFER + 24], 128
    mov dword [BOOT_V1_BUFFER + 32], 24

    mov byte [handoff_covered], 0
    mov cx, [active_map_count]
    mov si, [active_map_ptr]
.scan_handoff:
    test cx, cx
    jz .handoff_checked
    cmp dword [si + 16], 2
    jne .next
    ; The handoff lives below 4 GiB. A descriptor whose base is above
    ; 4 GiB cannot cover it, regardless of that descriptor's end address.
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
    cmp edx, 0
    jne .check_end
    cmp eax, BOOT_V1_END
    jb .next
.check_end:
    mov byte [handoff_covered], 1
.next:
    add si, 24
    dec cx
    jmp .scan_handoff
.handoff_checked:
    cmp byte [handoff_covered], 1
    jne .fail

    ; Copy at most 65 records from higher staging memory to the lower handoff
    ; area. Forward copying is overlap-safe because destination is always lower.
    mov cx, [active_map_count]
    cmp cx, E820_NORMALIZED_CAPACITY
    ja .fail
    mov [BOOT_V1_BUFFER + 28], cx
    mov si, [active_map_ptr]
    mov di, BOOT_V1_BUFFER + 128
    movzx ecx, cx
    imul ecx, 6
    cld
    rep movsd

    ; Publish the ABI magic last, after coverage and capacity validation.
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
remaining dw 0
chunk_sectors dw 0
load_segment dw 0
kernel_copied_bytes dd 0
current_lba_low dd 0
current_lba_high dd 0
range_start dd 0
range_end dd 0
range_cursor dd 0
range_covered db 0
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
e820_returned_size dd 0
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
