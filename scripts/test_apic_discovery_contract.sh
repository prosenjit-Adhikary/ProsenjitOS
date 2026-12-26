#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"
ACPI_MEMORY="$ROOT/kernel/acpi_memory.c"
APIC_HW="$ROOT/kernel/apic_hw.c"

probe="$(sed -n '/^static int kernel_apic_probe_bsp(/,/^uint64_t kernel_exception_count/p' "$KERNEL")"
[[ -n "$probe" ]] || { echo "BSP LAPIC probe function not found" >&2; exit 1; }

line_of() {
    local pattern="$1"
    local line
    line="$(grep -nFm1 "$pattern" <<<"$probe" | cut -d: -f1)"
    [[ -n "$line" ]] || { echo "missing LAPIC discovery step: $pattern" >&2; exit 1; }
    printf '%s\n' "$line"
}

read_msr="$(line_of 'pros_apic_read_base_msr(')"
decode_msr="$(line_of 'pros_apic_decode_base_msr(')"
validate_madt="$(line_of 'pros_apic_validate_madt_topology(')"
ram_disjoint="$(line_of 'pros_acpi_memory_range_disjoint_from_allowed(')"
map_mmio="$(line_of 'paging_map_mmio_region(')"
decode_registers="$(line_of 'pros_apic_decode_lapic_registers(')"
mask_lapic="$(line_of 'pros_apic_lapic_initialize(')"
bind_dispatch="$(line_of 'kernel_apic_interrupt_init(')"
(( read_msr < decode_msr && decode_msr < validate_madt &&
   validate_madt < ram_disjoint && ram_disjoint < map_mmio &&
   map_mmio < decode_registers && decode_registers < mask_lapic &&
   mask_lapic < bind_dispatch )) || {
    echo "LAPIC admission/map/read/mask/bind order is unsafe" >&2
    exit 1
}

if grep -Eq 'pros_apic_write_base_msr|pros_apic_lapic_timer_configure|pros_apic_encode_lapic_timer_lvt' <<<"$probe"; then
    echo "BSP discovery must not write IA32_APIC_BASE or activate the scheduler timer" >&2
    exit 1
fi

grep -Fq 'base.physical_base != boot_acpi_madt.local_apic_address' <<<"$probe"
grep -Fq 'base.x2apic_enabled' <<<"$probe"
grep -Fq 'base.globally_enabled' <<<"$probe"
grep -Fq 'base.is_bsp' <<<"$probe"
grep -Fq 'lapic.apic_id != (uint8_t)kernel_boot_xapic_id()' <<<"$probe"
grep -Fq 'paging_unmap_mmio_region(mapped, 0x1000u)' <<<"$probe"
grep -Fq 'PIC/PIT fallback retained' <<<"$probe"

grep -Fq 'pros_acpi_memory_range_disjoint_from_allowed' "$ACPI_MEMORY"
grep -Fq 'physical < range_end && range->base < end' "$ACPI_MEMORY"
grep -Fq 'registers[LAPIC_LVT_TIMER / 4u] = LAPIC_LVT_MASK' "$APIC_HW"
grep -Fq 'registers[LAPIC_SVR / 4u] = svr & ~(1u << 8)' "$APIC_HW"

echo "BSP LAPIC physical provenance, identity, masked-init and no-enable contracts passed."
