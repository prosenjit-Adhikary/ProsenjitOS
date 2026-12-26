#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
HW="$ROOT/kernel/apic_hw.c"
POLICY="$ROOT/kernel/apic.c"
KERNEL="$ROOT/kernel/kernel.c"

probe="$(sed -n '/^int pros_apic_probe_lapic(/,/^void pros_apic_unmap_lapic/p' "$HW")"
for token in \
    'pros_apic_read_base_msr' \
    'pros_apic_decode_base_msr' \
    'paging_map_mmio_region(base.physical_base, 0x1000u' \
    'registers[0x020u / 4u]' \
    'registers[0x030u / 4u]' \
    'pros_apic_validate_lapic_admission' \
    'paging_unmap_mmio_region(mapped, 0x1000u)'; do
    grep -Fq "$token" <<<"$probe" || {
        echo "LAPIC read-only probe is missing required admission/cleanup step: $token" >&2
        exit 1
    }
done
if grep -Eq 'pros_apic_write_base_msr|pros_apic_lapic_initialize|pros_apic_lapic_disable_delivery|registers\[[^]]+\][[:space:]]*=' <<<"$probe"; then
    echo "LAPIC probe must not write IA32_APIC_BASE or any LAPIC register" >&2
    exit 1
fi

admission="$(sed -n '/^int pros_apic_validate_lapic_admission(/,/^int pros_apic_validate_madt_topology/p' "$POLICY")"
for token in 'base->globally_enabled' 'base->x2apic_enabled' 'base->is_bsp' \
             'madt_lapic_address != base->physical_base' \
             'lapic->apic_id != expected_bsp_apic_id'; do
    grep -Fq "$token" <<<"$admission" || {
        echo "LAPIC pure admission policy is missing: $token" >&2
        exit 1
    }
done

grep -Fq 'pros_apic_probe_lapic(' "$KERNEL"
grep -Fq 'kernel_apic_lapic_registers(void)' "$KERNEL"
grep -Fq 'retaining PIC/PIT scheduler clock' "$KERNEL"
echo "Read-only BSP LAPIC MMIO admission and fallback contracts passed."
