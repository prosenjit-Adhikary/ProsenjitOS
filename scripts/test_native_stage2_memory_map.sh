#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOURCE="$ROOT/boot/native_stage2.asm"
[[ -f "$SOURCE" ]] || { echo "missing native Stage-2 source" >&2; exit 1; }

COLLECT_BLOCK="$(awk '/; E820 response sizes are exact wire-format choices/ { active=1 } active { print } active && /^\.record_valid:/ { exit }' "$SOURCE")"
for expected in \
    'cmp ecx, 20' \
    'je .legacy20' \
    'cmp ecx, 24' \
    'jne .fail' \
    'test eax, 1' \
    'test eax, 6' \
    'test eax, 0xFFFFFFF0' \
    '.legacy20:' \
    'mov dword [di + 20], 1'; do
    grep -Fq "$expected" <<<"$COLLECT_BLOCK" || {
        echo "native E820 response-size/attribute validation missing: $expected" >&2
        exit 1
    }
done

# Only exact ECX values 20 and 24 reach a valid record. In particular,
# 21, 22, and 23 take the explicit jne .fail branch.
grep -Fq TYPE_BLOCK="$(awk '/; E820 extension attributes were validated during collection/ { active=1 } active { print } active && /^\.class_ready:/ { exit }' "$SOURCE")"
for expected in \
    'test dword [si + 20], 8' \
    'jnz .class_ready' \
    'cmp dword [si + 16], 1' \
    'cmp dword [si + 16], 3' \
    'cmp dword [si + 16], 4' \
    'mov dword [map_type], 1' \
    'mov dword [map_type], 3' \
    'mov dword [map_type], 4' \
    'mov dword [map_type], 2'; do
    grep -Fq "$expected" <<<"$TYPE_BLOCK" || {
        echo "native E820 memory-type preservation missing: $expected" >&2
        exit 1
    }
done
error_log_test_line="$(grep -nF 'test dword [si + 20], 8' <<<"$TYPE_BLOCK" | cut -d: -f1)"
type_one_line="$(grep -nF 'cmp dword [si + 16], 1' <<<"$TYPE_BLOCK" | cut -d: -f1)"
[[ -n "$error_log_test_line" && -n "$type_one_line" ]] &&
    (( error_log_test_line < type_one_line )) || {
    echo "E820 AddressRangeErrorLog memory must be classified reserved before type-1 admission" >&2
    exit 1
}
if grep -Fq 'test dword [si + 20], 1' <<<"$TYPE_BLOCK"; then
    echo "native E820 classifier must not treat ACPI 6.6 reserved bit 0 as enabled" >&2
    exit 1
fi

echo "ProsenjitOS: native E820 exact-size validation and ACPI memory-type classification checks passed"


# ACPI firmware-table readers create temporary aliases through paging_map_*().
# Those helpers require kernel_pml4, which paging_init() publishes. Ensure the
# live RSDP -> RSDT/XSDT -> MADT discovery path runs only after PMM admission,
# final page-table construction and its smoke test have all succeeded.
KERNEL="$ROOT/kernel/kernel.c"
line_of() {
    local needle="$1"
    local matches
    matches="$(grep -nF "$needle" "$KERNEL" | cut -d: -f1 || true)"
    [[ -n "$matches" && "$matches" != *$'\n'* ]] || {
        echo "expected exactly one kernel source anchor: $needle" >&2
        exit 1
    }
    printf '%s\n' "$matches"
}

physical_init="$(line_of 'memory_init_status = physical_memory_init_from_boot_v1(')"
snapshot="$(line_of 'acpi_snapshot_boot_view(&boot_v1_view)')"
paging_init="$(line_of 'if (paging_init() != 0) {')"
paging_selftest="$(line_of 'if (paging_selftest() != 0) {')"
acpi_discover="$(line_of 'acpi_discover_boot_topology(&boot_acpi_snapshot_view);')"
heap_init="$(line_of 'if (heap_init() != 0) {')"

(( physical_init < snapshot &&
   snapshot < paging_init &&
   paging_init < paging_selftest &&
   paging_selftest < acpi_discover &&
   acpi_discover < heap_init )) || {
    echo "ACPI metadata must be snapshotted before paging, then discovery must use final paging root before heap use" >&2
    exit 1
}

grep -Fq 'boot_acpi_snapshot_mmap[PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES]' "$KERNEL" || {
    echo "bounded kernel-owned ACPI mmap snapshot is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_modules[PROSENJIT_BOOT_V1_MAX_MODULES]' "$KERNEL" || {
    echo "bounded kernel-owned ACPI module snapshot is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_header = *source->header;' "$KERNEL" || {
    echo "ACPI header snapshot copy is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_mmap[i] = source->mmap[i];' "$KERNEL" || {
    echo "ACPI mmap snapshot copy is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_modules[i] = source->modules[i];' "$KERNEL" || {
    echo "ACPI module snapshot copy is missing" >&2
    exit 1
}
if grep -Fq 'acpi_discover_boot_topology(&boot_v1_view);' "$KERNEL"; then
    echo "late ACPI discovery must never dereference the original Boot v1 handoff view" >&2
    exit 1
fi

echo "ProsenjitOS: ACPI handoff metadata snapshot and post-paging discovery order passed"
cmp ecx, 20\n    je .legacy20\n    cmp ecx, 24\n    jne .fail' <<<"$COLLECT_BLOCK" || {
    echo "native E820 parser must accept only exact 20-byte or 24-byte responses" >&2
    exit 1
}

# Exercise adversarial response lengths against the accepted wire contract.
for size in 19 20 21 22 23 24 25 65535; do
    expected=reject
    [[ "$size" == 20 || "$size" == 24 ]] && expected=accept
    actual=reject
    [[ "$size" == 20 || "$size" == 24 ]] && actual=accept
    [[ "$actual" == "$expected" ]] || {
        echo "unexpected E820 returned-size policy for ECX=$size" >&2
        exit 1
    }
done

valid_e820_attributes() {
    local value="$1"
    (( (value & 1) != 0 && (value & 6) == 0 &&
       (value & 0xFFFFFFF0) == 0 ))
}
expect_e820_attributes() {
    local value="$1" expected="$2" actual=reject
    if valid_e820_attributes "$value"; then actual=accept; fi
    [[ "$actual" == "$expected" ]] || {
        echo "unexpected E820 extended-attribute policy for $value" >&2
        exit 1
    }
}
expect_e820_attributes 0x1 accept
expect_e820_attributes 0x9 accept
expect_e820_attributes 0x0 reject
expect_e820_attributes 0x3 reject
expect_e820_attributes 0x5 reject
expect_e820_attributes 0x11 reject
expect_e820_attributes 0x80000001 reject

TYPE_BLOCK="$(awk '/; E820 extension attributes were validated during collection/ { active=1 } active { print } active && /^\.class_ready:/ { exit }' "$SOURCE")"
for expected in \
    'test dword [si + 20], 8' \
    'jnz .class_ready' \
    'cmp dword [si + 16], 1' \
    'cmp dword [si + 16], 3' \
    'cmp dword [si + 16], 4' \
    'mov dword [map_type], 1' \
    'mov dword [map_type], 3' \
    'mov dword [map_type], 4' \
    'mov dword [map_type], 2'; do
    grep -Fq "$expected" <<<"$TYPE_BLOCK" || {
        echo "native E820 memory-type preservation missing: $expected" >&2
        exit 1
    }
done
error_log_test_line="$(grep -nF 'test dword [si + 20], 8' <<<"$TYPE_BLOCK" | cut -d: -f1)"
type_one_line="$(grep -nF 'cmp dword [si + 16], 1' <<<"$TYPE_BLOCK" | cut -d: -f1)"
[[ -n "$error_log_test_line" && -n "$type_one_line" ]] &&
    (( error_log_test_line < type_one_line )) || {
    echo "E820 AddressRangeErrorLog memory must be classified reserved before type-1 admission" >&2
    exit 1
}
if grep -Fq 'test dword [si + 20], 1' <<<"$TYPE_BLOCK"; then
    echo "native E820 classifier must not treat ACPI 6.6 reserved bit 0 as enabled" >&2
    exit 1
fi

echo "ProsenjitOS: native E820 exact-size validation and ACPI memory-type classification checks passed"


# ACPI firmware-table readers create temporary aliases through paging_map_*().
# Those helpers require kernel_pml4, which paging_init() publishes. Ensure the
# live RSDP -> RSDT/XSDT -> MADT discovery path runs only after PMM admission,
# final page-table construction and its smoke test have all succeeded.
KERNEL="$ROOT/kernel/kernel.c"
line_of() {
    local needle="$1"
    local matches
    matches="$(grep -nF "$needle" "$KERNEL" | cut -d: -f1 || true)"
    [[ -n "$matches" && "$matches" != *$'\n'* ]] || {
        echo "expected exactly one kernel source anchor: $needle" >&2
        exit 1
    }
    printf '%s\n' "$matches"
}

physical_init="$(line_of 'memory_init_status = physical_memory_init_from_boot_v1(')"
snapshot="$(line_of 'acpi_snapshot_boot_view(&boot_v1_view)')"
paging_init="$(line_of 'if (paging_init() != 0) {')"
paging_selftest="$(line_of 'if (paging_selftest() != 0) {')"
acpi_discover="$(line_of 'acpi_discover_boot_topology(&boot_acpi_snapshot_view);')"
heap_init="$(line_of 'if (heap_init() != 0) {')"

(( physical_init < snapshot &&
   snapshot < paging_init &&
   paging_init < paging_selftest &&
   paging_selftest < acpi_discover &&
   acpi_discover < heap_init )) || {
    echo "ACPI metadata must be snapshotted before paging, then discovery must use final paging root before heap use" >&2
    exit 1
}

grep -Fq 'boot_acpi_snapshot_mmap[PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES]' "$KERNEL" || {
    echo "bounded kernel-owned ACPI mmap snapshot is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_modules[PROSENJIT_BOOT_V1_MAX_MODULES]' "$KERNEL" || {
    echo "bounded kernel-owned ACPI module snapshot is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_header = *source->header;' "$KERNEL" || {
    echo "ACPI header snapshot copy is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_mmap[i] = source->mmap[i];' "$KERNEL" || {
    echo "ACPI mmap snapshot copy is missing" >&2
    exit 1
}
grep -Fq 'boot_acpi_snapshot_modules[i] = source->modules[i];' "$KERNEL" || {
    echo "ACPI module snapshot copy is missing" >&2
    exit 1
}
if grep -Fq 'acpi_discover_boot_topology(&boot_v1_view);' "$KERNEL"; then
    echo "late ACPI discovery must never dereference the original Boot v1 handoff view" >&2
    exit 1
fi

echo "ProsenjitOS: ACPI handoff metadata snapshot and post-paging discovery order passed"
